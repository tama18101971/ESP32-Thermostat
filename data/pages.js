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

  function markSave() {
    settingsDirtyLocal = true;
    if (q('saveState')) T.setText(q('saveState'), 'Изменение ожидает сохранения…');
  }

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
          // [находка владельца 19.10.2026] Снимок обновляется и в общем
          // состоянии: иначе счётчик «Записи в Flash» на «Системе» ждал
          // ближайший 30-секундный опрос или F5.
          await T.refreshStatus();
          const st = T.state.last || {};
          if (!T.state.httpAlive) {
            T.setText(q('saveState'), `Применено (${cur}). Состояние записи проверить не удалось.`);
          } else if (st.system && st.system.settingsDirty) {
            T.setText(q('saveState'), `Не записано во Flash (устройство сообщает об отказе; ${cur}). Смотрите журнал.`);
          } else {
            T.setText(q('saveState'), `Сохранено во Flash (${cur}).`);
          }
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
    // ползунок с полем выключаются, а причина объясняется под ними. Иначе
    // ползунок двигается, значение в поле меняется, в ответ — тишина: ручная
    // уставка применена, но её перебивает расписание.
    const off = T.scheduleOverrides(s);
    const note = q('setpointActiveNote');
    if (note) {
      if (off && manual !== null && active !== null) {
        note.hidden = false;
        note.className = 'climate-sched-note';
        note.innerHTML = `<div class="climate-sched-info">${T.icon('schedule')}<span>Действует расписание (${active.toFixed(2)} °C) — ручная уставка (${manual.toFixed(2)} °C) заблокирована</span></div>`
          + `<a class="climate-sched-link" href="#/schedule">Расписание →</a>`;
      } else {
        note.hidden = true;
      }
    }
    const r = q('setpoint'), n = q('setpointNum');
    if (r) r.disabled = off;
    if (n) n.disabled = off;
    const ctrl = r ? r.closest('.ctrl') : null;
    if (ctrl) ctrl.classList.toggle('is-disabled', off);
    const act = q('activeSp');
    if (act) T.setText(act, (active === null ? '—' : active.toFixed(2) + ' °C'));
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <div class="grid">
        <section class="card span12" id="climateCard">
          <div class="card-header">
            <h2 class="card-title">${T.icon('climate')}<span>Управление отоплением</span></h2>
          </div>

          <div class="ctrl switch" style="padding:0.75rem 0;border-bottom:1px solid var(--line-light)">
            <div>
              <label for="autoMode" style="font-weight:600;font-size:0.95rem">Автоматическое регулирование</label>
              <div class="hint" style="margin-top:2px;font-size:0.8rem;color:var(--muted)">Управление нагревом по уставке и гистерезису</div>
            </div>
            <input type="checkbox" id="autoMode" class="toggle" role="switch" checked>
          </div>
          <div class="small" style="color:var(--faint);line-height:1.4">
            Выкл — реле удерживается выключенным, фазы аварийного режима замораживаются. Это «ручной OFF», а не пауза одного цикла.
          </div>

          <div class="stat-row" style="background:var(--surface-hover);padding:0.75rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line);margin:0.5rem 0">
            <span class="k" style="font-weight:600">Действующая уставка</span>
            <span class="v tabular" id="activeSp" style="font-weight:700;font-size:1.15rem;color:var(--setp)">—</span>
          </div>
          <div class="climate-sched-note" id="setpointActiveNote" hidden></div>

          <div class="ctrl" style="margin-top:0.5rem">
            <label for="setpoint">
              <span>Ручная уставка</span>
              <span class="hint" id="setpointHint">10 … 30 °C</span>
            </label>
            <div class="ctrl-row">
              <input type="range" id="setpoint" min="10" max="30" step="0.01" value="25" aria-label="Ручная уставка, ползунок">
              <input type="number" id="setpointNum" min="10" max="30" step="0.01" value="25.00" aria-label="Ручная уставка, значение" style="width:110px">
            </div>
          </div>

          <div class="ctrl" style="margin-top:0.75rem">
            <label for="hysteresis">
              <span>Гистерезис</span>
              <span class="hint" id="hysteresisHint">0.10 … 2.00 °C</span>
            </label>
            <div class="ctrl-row">
              <input type="range" id="hysteresis" min="0.1" max="2" step="0.01" value="0.5" aria-label="Гистерезис, ползунок">
              <input type="number" id="hysteresisNum" min="0.1" max="2" step="0.01" value="0.50" aria-label="Гистерезис, значение" style="width:110px">
            </div>
            <span class="hint" style="color:var(--faint);font-size:0.75rem">Ширина окна переключения: реле включается ниже Sp - Hy/2 и выключается выше Sp + Hy/2</span>
          </div>

          <div class="ctrl" style="margin-top:0.75rem">
            <label for="k">
              <span>K — коэффициент предсказания</span>
              <span class="hint" id="kHint">0.00 … 1.00</span>
            </label>
            <div class="ctrl-row">
              <input type="range" id="k" min="0" max="1" step="0.01" value="0.5" aria-label="K, ползунок">
              <input type="number" id="kNum" min="0" max="1" step="0.01" value="0.50" aria-label="K, значение" style="width:110px">
            </div>
            <span class="hint" style="color:var(--faint);font-size:0.75rem">Весовой коэффициент фильтра: больше значение — быстрее реакция, меньше — стабильнее при шумах</span>
          </div>

          <div class="row small" id="saveState" style="margin-top:1rem;padding:0.75rem 1rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line);color:var(--muted)">
            Изменения сохраняются в Flash через 5 с после последнего изменения.
          </div>
        </section>
      </div>`;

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
// Страница «График» (UI 4.0).
// Градиентная заливка под кривой температуры + интерактивный курсор-перекрестие
// с подсказкой при наведении мышкой или касании на смартфоне.
// Контракт /api/graph и /api/graph/history и календарная ось [BUG-065] сохранены.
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
  let resizeTimer = null;
  let resizeObserver = null;
  let hoverIdx = -1;
  let plotMeta = null;

  const q = (id) => root && root.querySelector('#' + id);
  const NO_TEMP = -2000;

  function bleActiveNow() {
    const s = T.state.last;
    if (!s) return false;
    if (s.sourceActiveBle !== undefined) return !!s.sourceActiveBle;
    return !!(s.source && s.source.active === 'ble');
  }

  function syncLegend() {
    const sw = q('legFiltSw');
    if (sw) sw.className = (range === '6d' || bleActiveNow()) ? 'l-raw' : 'l-filt';
    const lt = q('legFiltText');
    if (lt) T.setText(lt, range === '6d' ? 'температура (средняя за час)'
      : (bleActiveNow() ? 'температура · источник BLE' : 'температура · источник DS18B20'));
  }

  function hoursLabel(t) {
    const nowSec = (T.state.last && T.state.last.system) ? (T.state.last.system.uptimeSeconds || 0) : 0;
    const hoursAgo = Math.round((nowSec - t) / 3600);
    if (hoursAgo <= 0) return 'сейчас';
    if (hoursAgo < 24) return `-${hoursAgo} ч`;
    return `-${Math.round(hoursAgo / 24)} дн`;
  }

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
      T.setText(el, `24 ч · шаг 5 мин, из памяти · доступно ${h.toFixed(1)} ч`
        + ' · наведите или проведите пальцем для точных значений');
    }
  }

  function formatPointTime(xVal, useEpoch) {
    if (!useEpoch) return range === '6d' ? `час #${Math.round(xVal / 3600)}` : hoursLabel(xVal);
    const off = (T.state.clock.offsetMin || 0) * 60;
    const utcEpoch = (range === '6d') ? (xVal - off) : xVal;
    return `${T.dateStr(utcEpoch).slice(0, 5)} ${T.timeStr(utcEpoch).slice(0, 5)}`;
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
    const padL = 40, padR = 24, padT = 16, padB = 24;
    const iw = w - padL - padR, ih = h - padT - padB;
    const tip = q('chartTip');
    plotMeta = null;
    if (tip) tip.classList.remove('show');
    const s = T.state.last;
    const fresh = T.hasFreshState();
    const liveTemp = fresh && s?.temperatureValid && Number.isFinite(s.temperature)
      ? Math.round(s.temperature * 100) : NO_TEMP;

    let pts, useEpoch = false;
    if (range === '6d') {
      const valid = (hours || []).filter((a) => a[5] !== 0);
      if (!valid.length) {
        g.fillStyle = C('--muted'); g.font = '12px system-ui'; g.textAlign = 'center';
        g.fillText('история ещё не накоплена (нужен 1 час работы)', w / 2, h / 2);
        return;
      }
      const clk = (T.state.last && T.state.last.clock) || {};
      const baseHour = clk.graphBaseEpochHour || 0;
      useEpoch = !!(T.state.clock.valid && clk.graphTimeKnown && baseHour);
      const toX = (idx) => (useEpoch ? (baseHour + idx) : idx) * 3600;
      pts = [];
      let prevIdx = null, prevX = null;
      for (const a of valid) {
        const idx = a[0];
        const x = toX(idx);
        if (prevIdx !== null && (useEpoch ? x - prevX > 3600 + 90 : idx - prevIdx > 1)) {
          pts.push([toX(Math.floor((prevIdx + idx) / 2)), NO_TEMP, NO_TEMP, NO_TEMP, 0, 0]);
        }
        pts.push([x, a[1], NO_TEMP, NO_TEMP, 0, 0]);
        prevIdx = idx;
        prevX = x;
      }
      if (useEpoch && liveTemp !== NO_TEMP) {
        const xNow = T.state.clock.epoch + (T.state.clock.offsetMin || 0) * 60;
        const lastX = pts[pts.length - 1][0];
        if (xNow > lastX) {
          pts.push([xNow, liveTemp, NO_TEMP, NO_TEMP, 0, 2]);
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
      if (fresh && Number.isFinite(up)) {
        const sp = T.activeSetpointOf(s) ?? s.setpoint;
        const x = useEpoch ? T.state.clock.epoch : up;
        if (x >= (pts[pts.length - 1]?.[0] ?? 0)) {
          pts.push([x, liveTemp, NO_TEMP, Number.isFinite(sp) ? Math.round(sp * 100) : NO_TEMP,
                    s.relay ? 1 : 0, 1]);
        }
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
      if (p[1] > -1000) { tmin = Math.min(tmin, p[1]); tmax = Math.max(tmax, p[1]); }
      if (p[3] > -1000) { tmin = Math.min(tmin, p[3]); tmax = Math.max(tmax, p[3]); }
    }
    if (!isFinite(tmin) || !isFinite(tmax)) return;
    if (tmax - tmin < 1) { tmax += 0.5; tmin -= 0.5; }
    const pad = (tmax - tmin) * 0.14;
    tmin -= pad; tmax += pad;

    const t0 = pts[0][0], t1 = pts[pts.length - 1][0];
    const span = Math.max(1, t1 - t0);
    const X = (t) => padL + ((t - t0) / span) * iw;
    const Y = (v) => padT + ih - ((v - tmin) / (tmax - tmin)) * ih;

    plotMeta = { pts, X };

    // Горизонтальная сетка
    g.strokeStyle = C('--line'); g.lineWidth = 1;
    g.fillStyle = C('--muted'); g.font = '10px system-ui'; g.textAlign = 'right'; g.textBaseline = 'middle';
    const stepC = ((tmax - tmin) / 4) / 100;
    const dec = stepC >= 0.1 ? 1 : 2;
    for (let i = 0; i <= 4; i++) {
      const v = tmin + (tmax - tmin) * i / 4;
      const y = Y(v);
      g.beginPath(); g.moveTo(padL, y); g.lineTo(w - padR, y); g.stroke();
      g.fillText((v / 100).toFixed(dec) + '°', padL - 6, y);
    }

    // Ось времени [BUG-065]
    g.textAlign = 'center'; g.textBaseline = 'top';
    if (useEpoch) {
      const off = (T.state.clock.offsetMin || 0) * 60;
      const toLocal = (x) => (range === '6d' ? x : x + off);
      const geoOf = (tl) => (range === '6d' ? tl : tl - off);
      const fmtT = (tl) => T.timeStr(tl - off).slice(0, 5);
      const fmtD = (tl) => T.dateStr(tl - off).slice(0, 5);
      const DAY = 86400;
      const l0 = toLocal(t0), l1 = toLocal(t1);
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
      marks.push({ x: padL, text: range === '6d' ? fmtD(l0) : fmtT(l0), prio: 2, line: false, day: false });
      marks.push({ x: w - padR, text: fmtT(l1), prio: 2, line: false, day: false });
      for (const m of marks) {
        if (!m.line) continue;
        g.strokeStyle = m.day ? C('--muted') : C('--line');
        g.globalAlpha = m.day ? 0.35 : 0.7;
        g.beginPath(); g.moveTo(m.x, padT); g.lineTo(m.x, padT + ih); g.stroke();
      }
      g.globalAlpha = 1;
      const yLab = h - padB + 6;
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
      g.fillText(range === '6d' ? `${Math.round(span / 3600)} ч назад` : hoursLabel(t0), padL, h - padB + 6);
      g.fillText(range === '6d' ? 'сейчас' : hoursLabel(t1), w - padR, h - padB + 6);
    }

    // Полосы нагрева
    g.fillStyle = C('--heat'); g.globalAlpha = 0.13;
    for (let i = 1; i < pts.length; i++) {
      if (pts[i][4]) {
        const x0 = X(pts[i - 1][0]), x1 = X(pts[i][0]);
        g.fillRect(x0, padT, Math.max(1.2, x1 - x0), ih);
      }
    }
    g.globalAlpha = 1;

    // Мягкая градиентная заливка под сегментами кривой температуры
    const mainColor = C((range === '6d' || bleActive) ? '--raw' : '--filt');
    const areaGrad = g.createLinearGradient(0, padT, 0, padT + ih);
    areaGrad.addColorStop(0, mainColor);
    areaGrad.addColorStop(1, 'transparent');
    g.save();
    g.globalAlpha = 0.18;
    g.fillStyle = areaGrad;
    let segStart = -1;
    const flushArea = (endIdx) => {
      if (segStart < 0 || endIdx <= segStart) return;
      g.beginPath();
      for (let k = segStart; k <= endIdx; k++) {
        const px = X(pts[k][0]), py = Y(pts[k][1]);
        if (k === segStart) g.moveTo(px, py);
        else g.lineTo(px, py);
      }
      g.lineTo(X(pts[endIdx][0]), padT + ih);
      g.lineTo(X(pts[segStart][0]), padT + ih);
      g.closePath();
      g.fill();
    };
    for (let i = 0; i < pts.length; i++) {
      if (pts[i][5] === 2 || pts[i][1] <= -1000) {
        flushArea(i - 1);
        segStart = -1;
      } else if (segStart < 0) {
        segStart = i;
      }
    }
    flushArea(pts.length - 1);
    g.restore();

    const line = (idx, color, width, dashed) => {
      g.save();
      if (dashed) g.setLineDash([4, 4]);
      g.strokeStyle = color; g.lineWidth = width; g.lineJoin = 'round';
      g.beginPath();
      let started = false;
      for (const p of pts) {
        if (p[5] === 2) continue;
        if (p[idx] <= -1000) { started = false; continue; }
        const x = X(p[0]), y = Y(p[idx]);
        if (!started) { g.moveTo(x, y); started = true; } else g.lineTo(x, y);
      }
      g.stroke();
      g.restore();
    };
    line(3, C('--setp'), 1.5, true);
    line(1, mainColor, (range === '6d') ? 1.8 : 2.3, false);

    syncLegend();

    const liveP = pts[pts.length - 1];
    if (range === '6d' && liveP[5] === 2) {
      const prev = pts[pts.length - 2];
      if (prev && prev[1] > -1000) {
        g.strokeStyle = C('--raw'); g.lineWidth = 1.6;
        if (liveP[0] - prev[0] > 3600 + 90) g.setLineDash([4, 4]);
        g.beginPath();
        g.moveTo(X(prev[0]), Y(prev[1]));
        g.lineTo(X(liveP[0]), Y(liveP[1]));
        g.stroke();
        g.setLineDash([]);
      }
    }

    const lastP = liveP[5] === 2 ? pts[pts.length - 2] : liveP;
    const drawDot = (p) => {
      if (p[1] <= -1000) return;
      g.fillStyle = p[4] ? C('--heat') : mainColor;
      g.beginPath(); g.arc(X(p[0]), Y(p[1]), 3.5, 0, Math.PI * 2); g.fill();
    };
    drawDot(lastP);
    if (liveP !== lastP) drawDot(liveP);

    // Интерактивный курсор-перекрестие
    if (hoverIdx >= 0 && hoverIdx < pts.length && pts[hoverIdx][1] > -1000) {
      const p = pts[hoverIdx];
      const cx = X(p[0]), cy = Y(p[1]);
      g.save();
      g.strokeStyle = C('--fg'); g.globalAlpha = 0.3; g.lineWidth = 1;
      g.beginPath(); g.moveTo(cx, padT); g.lineTo(cx, padT + ih); g.stroke();
      g.globalAlpha = 1;
      g.fillStyle = p[4] ? C('--heat') : mainColor;
      g.beginPath(); g.arc(cx, cy, 5, 0, Math.PI * 2); g.fill();
      g.strokeStyle = C('--bg'); g.lineWidth = 2; g.stroke();
      g.restore();

      if (tip) {
        let html = `<div style="color:var(--muted)">${T.esc(formatPointTime(p[0], useEpoch))}</div>`
          + `<div>Темп: <b style="color:var(--accent)">${(p[1] / 100).toFixed(2)}°C</b></div>`;
        if (range === '24h' && p[3] > -1000) {
          html += `<div>Уставка: <b>${(p[3] / 100).toFixed(2)}°C</b></div>`
            + `<div style="color:${p[4] ? 'var(--heat)' : 'var(--muted)'}">${p[4] ? '● Нагрев ON' : '○ Ожидание'}</div>`;
        }
        tip.innerHTML = html;
        tip.classList.add('show');
        const width = tip.offsetWidth;
        const left = cx + 12 + width <= w ? cx + 12 : cx - 12 - width;
        tip.style.left = Math.max(4, Math.min(w - width - 4, left)) + 'px';
      }
    } else if (tip) {
      tip.classList.remove('show');
    }
  }

  function handlePointer(ev) {
    if (!plotMeta || !plotMeta.pts.length) return;
    const cv = q('chart');
    if (!cv) return;
    const rect = cv.getBoundingClientRect();
    const clientX = ev.clientX;
    const px = clientX - rect.left;
    let best = -1, bestDist = Infinity;
    for (let i = 0; i < plotMeta.pts.length; i++) {
      if (plotMeta.pts[i][1] <= -1000) continue;
      const d = Math.abs(plotMeta.X(plotMeta.pts[i][0]) - px);
      if (d < bestDist) { bestDist = d; best = i; }
    }
    if (best !== hoverIdx) {
      hoverIdx = best;
      draw();
    }
  }

  function clearPointer() {
    if (hoverIdx === -1) return;
    hoverIdx = -1;
    draw();
  }

  function resizeChart() {
    clearTimeout(resizeTimer);
    resizeTimer = setTimeout(draw, 80);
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

  function syncRangeUI() {
    q('range24').classList.toggle('on', range === '24h');
    q('range24').setAttribute('aria-pressed', range === '24h' ? 'true' : 'false');
    q('range6d').classList.toggle('on', range === '6d');
    q('range6d').setAttribute('aria-pressed', range === '6d' ? 'true' : 'false');
    for (const id of ['legSetp', 'legRel']) {
      const el = q(id);
      if (el) el.hidden = (range === '6d');
    }
    syncLegend();
  }

  function setRange(r) {
    range = r;
    hoverIdx = -1;
    syncRangeUI();
    if (r === '6d') loadGraphHistory();
    else { updateHint(); draw(); }
  }

  function mount(el) {
    root = el;
    hoverIdx = -1;
    root.innerHTML = `
      <div class="grid">
        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('graph')}<span>График температуры</span></h2>
            <div class="seg" role="group" aria-label="Период графика">
              <button id="range24" class="segbtn on" type="button" aria-pressed="true">24 ч</button>
              <button id="range6d" class="segbtn" type="button" aria-pressed="false">6 сут</button>
            </div>
          </div>
          <div class="chart-wrap">
            <canvas id="chart" role="img" aria-label="График температуры за выбранный период"></canvas>
            <div class="chart-tip tabular" id="chartTip"></div>
          </div>
          <div class="legend">
            <span id="legFilt"><i id="legFiltSw" class="l-filt"></i><span id="legFiltText">температура · источник DS18B20</span></span>
            <span id="legSetp"><i class="l-setp"></i>уставка</span>
            <span id="legRel"><i class="l-relay"></i>реле</span>
          </div>
          <div class="row small" id="graphHint" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted)">—</div>
        </section>
      </div>`;

    q('range24').addEventListener('click', () => setRange('24h'));
    q('range6d').addEventListener('click', () => setRange('6d'));

    const cv = q('chart');
    cv.addEventListener('pointermove', handlePointer);
    cv.addEventListener('pointerdown', handlePointer);
    for (const event of ['pointerleave', 'pointercancel']) cv.addEventListener(event, clearPointer);
    cv.addEventListener('pointerup', (ev) => { if (ev.pointerType !== 'mouse') clearPointer(); });

    syncRangeUI();
    window.addEventListener('resize', resizeChart);
    window.addEventListener('orientationchange', resizeChart);
    if (window.ResizeObserver) {
      resizeObserver = new ResizeObserver(resizeChart);
      resizeObserver.observe(cv.parentElement);
    }
    updateHint();
    loadGraph();
    timer = setInterval(loadGraph, 30000);
  }

  function live() {
    const now = Date.now();
    if (now - lastDraw > 5000 && hoverIdx < 0) { lastDraw = now; draw(); }
  }

  function themeChanged() {
    lastDraw = Date.now();
    draw();
  }

  function unmount() {
    clearInterval(timer); timer = null;
    clearTimeout(resizeTimer);
    resizeObserver?.disconnect();
    resizeObserver = null;
    window.removeEventListener('resize', resizeChart);
    window.removeEventListener('orientationchange', resizeChart);
    hoverIdx = -1;
    plotMeta = null;
    root = null;
  }

  T.register('graph', { mount, unmount, live, themeChanged });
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
        <td class="${hasTime && start ? 'tabular' : 'no-time'}">${start || '—'}</td>
        <td class="ta-r tabular">${T.fmtDur(c.seconds)}</td>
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
        <td class="tabular">${r.date}</td>
        <td class="tabular">${r.start}</td>
        <td class="${r.cls}" style="font-weight:700">${r.type}</td>
        <td class="ta-r tabular" style="font-weight:600">${r.dur}</td>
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
      <div class="grid">
        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('history')}<span>Последние циклы работы</span></h2>
          </div>
          <div class="history-tiles">
            <div class="history-tile">
              <div class="label">Последний нагрев</div>
              <div class="value tabular" id="lastHeating" style="color:var(--heat)">--</div>
            </div>
            <div class="history-tile">
              <div class="label">Последнее остывание</div>
              <div class="value tabular" id="lastCooling" style="color:var(--cold)">--</div>
            </div>
            <div class="history-tile">
              <div class="label">Текущий цикл</div>
              <div class="value tabular" id="curCycle" style="color:var(--fg)">--</div>
            </div>
          </div>
          <div class="banner warn" id="interrupted" hidden style="margin-top:0.75rem"></div>
          <div class="banner bad" id="lostCycles" hidden style="margin-top:0.75rem"></div>
        </section>

        <section class="card span6">
          <div class="card-header">
            <h2 class="card-title" style="color:var(--heat)">${T.icon('flame')}<span>Циклы нагрева</span></h2>
          </div>
          <div class="tbl-wrap">
            <table class="tbl">
              <thead><tr><th>Начало</th><th class="ta-r">Длительность</th></tr></thead>
              <tbody id="heatingList"><tr class="empty"><td colspan="2">нет данных</td></tr></tbody>
            </table>
          </div>
        </section>

        <section class="card span6">
          <div class="card-header">
            <h2 class="card-title" style="color:var(--cold)">${T.icon('climate')}<span>Циклы остывания</span></h2>
          </div>
          <div class="tbl-wrap">
            <table class="tbl">
              <thead><tr><th>Начало</th><th class="ta-r">Длительность</th></tr></thead>
              <tbody id="coolingList"><tr class="empty"><td colspan="2">нет данных</td></tr></tbody>
            </table>
          </div>
        </section>

        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('history')}<span>Журнал циклов</span></h2>
          </div>
          <div class="tbl-wrap">
            <table class="tbl">
              <thead><tr><th>Дата</th><th>Начало</th><th>Тип</th><th class="ta-r">Длительность</th></tr></thead>
              <tbody id="cycTableBody"><tr class="empty"><td colspan="4">нет данных</td></tr></tbody>
            </table>
          </div>
          <div class="row small" id="cycTableNote" hidden style="padding:0.75rem 1rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.75rem"></div>
        </section>
      </div>`;

    if (T.state.last) live(T.state.last);
    loadHistory();
    timer = setInterval(loadHistory, 60000);
  }

  function unmount() { clearInterval(timer); timer = null; root = null; }

  T.register('history', { mount, unmount, live });
})();

// ---- schedule.js ----
'use strict';
// Страница «Расписание» (UI 4.0).
// Тепловая суточная шкала с цветовым кодированием температуры и маркером «СЕЙЧАС».
// Контракт: GET /api/schedule отдаёт уставки в сотых градуса, PUT принимает в градусах.
(function () {
  const T = window.TH;
  let root = null;
  let clockTimer = null;
  const sched = { points: [], enabled: false, dirty: false, loaded: false };
  const q = (id) => root && root.querySelector('#' + id);

  function tempColor(t) {
    const f = Math.min(1, Math.max(0, (t - 16) / 10));
    const r = Math.round(68 + f * 187);
    const g = Math.round(132 - f * 28);
    const b = Math.round(212 - f * 174);
    return `rgb(${r},${g},${b})`;
  }

  function syncNowMarker() {
    const marker = q('schedNowMarker');
    if (!marker) return;
    if (T.hasFreshState() && T.state.clock.valid && T.state.clock.epoch) {
      const m = T.nextPointMinute(T.state.clock.epoch);
      marker.hidden = false;
      const position = (m / 1440 * 100).toFixed(2) + '%';
      marker.style.left = position;
      q('schedNowLabel').style.setProperty('--sched-now-position', position);
      q('schedNowLabel').hidden = false;
    } else {
      marker.hidden = true;
      q('schedNowLabel').hidden = true;
    }
  }

  function renderTimeline() {
    const bar = q('schedTimeline');
    if (!bar) return;
    const validPoints = sched.points.filter((p) => Number.isInteger(p.minute) && Number.isFinite(p.setpoint));
    if (!validPoints.length) {
      bar.innerHTML = '<div style="padding:0.85rem;text-align:center;color:var(--faint);font-size:0.82rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line)">Расписание не задано — постоянная уставка 24 ч</div>';
      return;
    }
    const sorted = validPoints.sort((a, b) => a.minute - b.minute);
    let segs = '';
    const lastSp = sorted[sorted.length - 1].setpoint / 100;

    let prevMin = 0;
    let prevSp = lastSp;

    for (let i = 0; i < sorted.length; i++) {
      const p = sorted[i];
      const dur = p.minute - prevMin;
      if (dur > 0) {
        const pct = (dur / 1440 * 100).toFixed(2);
        segs += `<div class="sched-seg" style="width:${pct}%;background:${tempColor(prevSp)}" title="${T.minStr(prevMin)}–${T.minStr(p.minute)}: ${prevSp.toFixed(1)}°C">${dur >= 110 ? prevSp.toFixed(1) + '°' : ''}</div>`;
      }
      prevMin = p.minute;
      prevSp = p.setpoint / 100;
    }
    const rem = 1440 - prevMin;
    if (rem > 0) {
      const pct = (rem / 1440 * 100).toFixed(2);
      segs += `<div class="sched-seg" style="width:${pct}%;background:${tempColor(prevSp)}" title="${T.minStr(prevMin)}–24:00: ${prevSp.toFixed(1)}°C">${rem >= 110 ? prevSp.toFixed(1) + '°' : ''}</div>`;
    }

    bar.innerHTML = `
      <div class="sched-ribbon-wrap">
        <div class="sched-now" id="schedNowMarker" hidden></div>
        <span class="sched-now-label" id="schedNowLabel" hidden>Сейчас</span>
        <div class="sched-ribbon">${segs}</div>
        <div class="sched-axis tabular"><span>00:00</span><span>06:00</span><span>12:00</span><span>18:00</span><span>24:00</span></div>
      </div>`;
    syncNowMarker();
  }

  function renderEditor() {
    const box = q('schedPoints');
    const cnt = q('schedPointCount');
    if (cnt) T.setText(cnt, `${sched.points.length} / 8`);
    renderTimeline();
    if (!box) return;
    if (!sched.points.length) {
      box.innerHTML = '<div class="small" style="padding:1rem;text-align:center;color:var(--muted);background:var(--surface-hover);border-radius:var(--radius-sm);border:1px dashed var(--line)">'
        + 'Точек нет. Добавьте первую — расписание станет суточным: уставка между точками постоянна.</div>';
      return;
    }
    const limits = T.state.limits || { setpointMin: 10, setpointMax: 30 };
    box.innerHTML = sched.points.map((p, i) => `
      <div class="sched-pt" data-i="${i}">
        <span class="tabular sched-pt-num">#${i + 1}</span>
        <input type="time" class="sp-min tabular" value="${T.minStr(p.minute)}" step="60"
               aria-label="Время точки ${i + 1}">
        <input type="number" class="sp-val tabular" value="${Number.isFinite(p.setpoint) ? (p.setpoint / 100).toFixed(2) : ''}"
               step="0.01" min="${limits.setpointMin}" max="${limits.setpointMax}" aria-label="Уставка точки ${i + 1}">
        <span class="unit">°C</span>
        <button type="button" class="sched-x" data-del="${i}"
                aria-label="Удалить точку ${i + 1}" title="Удалить точку">×</button>
      </div>`).join('');
  }

  function markDirty() {
    sched.dirty = true;
    renderTimeline();
    if (q('schedSaveState')) T.setText(q('schedSaveState'), 'Есть несохранённые правки. Нажмите «Сохранить».');
  }

  function renderLive(s) {
    if (!root) return;
    syncNowMarker();
    const manual = (typeof s.setpoint === 'number') ? s.setpoint : null;
    const active = T.activeSetpointOf(s);
    if (q('schedManual')) T.setText(q('schedManual'), (manual === null ? '—' : manual.toFixed(2) + ' °C'));
    if (q('schedActive')) T.setText(q('schedActive'), (active === null ? '—' : active.toFixed(2) + ' °C'));
    const sc = s.schedule || {};
    if (q('schedState')) T.setText(q('schedState'), T.SCHED_STATE_TEXT[sc.state] || T.SCHED_STATE_TEXT.off);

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
    const limits = T.state.limits || { setpointMin: 10, setpointMax: 30 };
    for (const p of sched.points) {
      if (!Number.isInteger(p.minute)) { T.toast('У одной из точек не задано время', 'error'); return; }
      if (!Number.isFinite(p.setpoint) || p.setpoint / 100 < limits.setpointMin || p.setpoint / 100 > limits.setpointMax) {
        T.toast('Проверьте уставку каждой точки расписания.', 'error');
        return;
      }
      minutes.push(p.minute);
      setpoints.push(p.setpoint / 100);
    }
    try {
      const res = await T.putJSON('/api/schedule', {
        enabled: q('schedEnabled').checked, minutes, setpoints,
      });
      sched.dirty = false;
      await load(true);
      setTimeout(() => T.refreshStatus(), 6500);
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
      <div class="grid">
        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('schedule')}<span>Суточное расписание</span></h2>
            <span class="pill" id="schedPointCount">0 / 8</span>
          </div>

          <div class="ctrl switch" style="padding:0.65rem 0;border-bottom:1px solid var(--line-light)">
            <div>
              <label for="schedEnabled" style="font-weight:600;font-size:0.95rem">Расписание активно</label>
              <div class="hint" style="margin-top:2px;font-size:0.8rem;color:var(--muted)">Автоматическая смена уставки по суточным точкам</div>
            </div>
            <input type="checkbox" id="schedEnabled" class="toggle" role="switch">
          </div>

          <div class="mini-grid">
            <div class="mini-tile">
              <div class="mt-k">Ручная уставка</div>
              <div class="mt-v tabular" id="schedManual">—</div>
            </div>
            <div class="mini-tile">
              <div class="mt-k">Действующая уставка</div>
              <div class="mt-v tabular" id="schedActive" style="color:var(--accent)">—</div>
            </div>
          </div>

          <div class="row small" id="schedState" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted)">—</div>
          <div class="row small" id="schedNext" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted)">—</div>

          <div style="margin-top:0.25rem">
            <h3 class="label" style="margin-bottom:0.45rem">Суточный профиль</h3>
            <div id="schedTimeline"></div>
          </div>

          <div style="margin-top:0.5rem">
            <h3 class="label" style="margin-bottom:0.45rem">Точки переключения</h3>
            <div id="schedPoints" class="sched-pts"></div>
          </div>

          <div class="btnrow">
            <button id="btnSchedAdd" class="btn" type="button">${T.icon('plus')} Добавить точку</button>
            <button id="btnSchedSave" class="btn primary" type="button">Сохранить</button>
          </div>

          <div class="row small" id="schedSaveState" style="padding:0.72rem 0.95rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line);color:var(--muted)">
            Изменения применяются сразу и записываются во Flash через 5 с без изменений.
          </div>
        </section>
      </div>`;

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
    clockTimer = setInterval(syncNowMarker, 2000);
  }

  function unmount() {
    clearInterval(clockTimer);
    root = null;
  }

  T.register('schedule', { mount, unmount, live: renderLive });
})();

// ---- sensors.js ----
'use strict';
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
    // [AUD-018] Прогрев фильтров: в первые секунды после загрузки (и после
    // восстановления) регулятор работает по СЫРОМУ значению. Раньше признак
    // был только в API, и в интерфейсе незаметно было, что температура
    // «прыгает» — владелец искал причину в датчике.
    const skipLine = q('skipFiltersLine');
    if (skipLine) skipLine.hidden = !s.skipFilters;
    const dsRow = q('sensorsDsRow');
    if (dsRow) {
      dsRow.hidden = !bleActive;
      if (bleActive) {
        const dsValid = !!(s.sensor0 || s.sensor1);
        T.setText(q('sensorsDsAvg'), dsValid && s.filteredTemperature !== undefined
          ? Number(s.filteredTemperature).toFixed(2) + ' °C' : '—');
      }
    }

    // [находка владельца 19.10.2026] Системные счётчики неисправностей жили
    // картой «Диагностика» на «Системе» и дублировали карточку датчика. Теперь
    // они здесь: строка видна ТОЛЬКО когда что-то случилось — «исправно» уже
    // говорят плашки OK. Поканальные счётчики — в «Подробно» карточки выше.
    // lossEvents — СОБЫТИЯ потери канала; readGlitches — одиночные неудачные
    // чтения, которые канал пережил; crcErrors — значения ВНЕ диапазона, а не
    // ошибки CRC шины (библиотека отдаёт -127 и при обрыве, и при CRC).
    const dg = (s.system && s.system.diagnostics) || {};
    const dgParts = [];
    if (dg.crcErrors) dgParts.push(`вне диапазона: ${dg.crcErrors}`);
    if (dg.lossEvents) dgParts.push(`обрыв: ${dg.lossEvents}`);
    if (dg.powerOnResets) dgParts.push(`перезапуск: ${dg.powerOnResets}`);
    if (dg.stuckTrips) dgParts.push(`залипаний: ${dg.stuckTrips}`);
    if (dg.stuckFalseAlarms) dgParts.push(`ложных тревог: ${dg.stuckFalseAlarms}`);
    if (dg.readGlitches) dgParts.push(`сбоев чтения: ${dg.readGlitches}`);
    const dgLine = q('sensorDiagLine');
    if (dgLine) {
      dgLine.hidden = dgParts.length === 0;
      if (dgParts.length) {
        T.setText(dgLine, 'Неисправности с перезагрузки — ' + dgParts.join(' · ')
          + '. Подробно — в карточке датчика.');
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

  function mount(el) {
    root = el;
    root.innerHTML = `
      <div class="grid">
        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('sensors')}<span>Датчики температуры DS18B20</span></h2>
          </div>
          <div class="sensor-grid">
            <div class="sensor" id="sensor0Box">
              <div style="display:flex;justify-content:space-between;align-items:center">
                <div class="sname">Датчик 1</div>
                <span class="pill" id="sensor0State">unknown</span>
              </div>
              <div class="sval tabular" id="sensor0Temp">--.-- °C</div>
              <div class="srom tabular" id="sensor0Rom">—</div>
              <details class="ble-details" style="margin-top:0.5rem">
                <summary>Подробно</summary>
                <div class="ble-detail-row"><span>Ром-адрес</span><b id="sensor0RomD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Канал</span><b id="sensor0SlotD">—</b></div>
                <div class="ble-detail-row"><span>Отсутствует, ресканов</span><b id="sensor0AbsentD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Ошибок чтения</span><b id="sensor0FailsD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Значение вне диапазона</span><b id="sensor0CrcD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Обрыв</span><b id="sensor0LossD" class="tabular">—</b></div>
              </details>
            </div>
            <div class="sensor" id="sensor1Box">
              <div style="display:flex;justify-content:space-between;align-items:center">
                <div class="sname">Датчик 2</div>
                <span class="pill" id="sensor1State">unknown</span>
              </div>
              <div class="sval tabular" id="sensor1Temp">--.-- °C</div>
              <div class="srom tabular" id="sensor1Rom">—</div>
              <details class="ble-details" style="margin-top:0.5rem">
                <summary>Подробно</summary>
                <div class="ble-detail-row"><span>Ром-адрес</span><b id="sensor1RomD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Канал</span><b id="sensor1SlotD">—</b></div>
                <div class="ble-detail-row"><span>Отсутствует, ресканов</span><b id="sensor1AbsentD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Ошибок чтения</span><b id="sensor1FailsD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Значение вне диапазона</span><b id="sensor1CrcD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Обрыв</span><b id="sensor1LossD" class="tabular">—</b></div>
              </details>
            </div>
          </div>
          <div class="row small" id="sensorDiagLine" hidden style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.5rem"></div>
          <div class="row small" id="recoveryLine" hidden style="padding:0.65rem 0.85rem;background:var(--warn-soft);border-radius:var(--radius-xs);color:var(--warn);margin-top:0.5rem">
            Восстановление: <b id="recoverySamples" class="tabular">0</b> / 5 валидных измерений
          </div>
          <div class="row small" id="skipFiltersLine" hidden style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.5rem">
            Фильтры прогреваются: показывается сырое значение датчика
          </div>
          <div class="row" style="margin-top:0.5rem"><span class="pill warn" id="sensorDivergence" hidden></span></div>
          <div class="stat-row" style="background:var(--surface-hover);padding:0.75rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line);margin-top:0.75rem">
            <span class="k" id="sensorsAvgLabel" style="font-weight:600">Средняя (регулятор)</span>
            <span class="v tabular" id="sensorsAvg" style="font-weight:700;font-size:1.15rem;color:var(--fg)">—</span>
          </div>
          <div class="stat-row" id="sensorsDsRow" hidden style="background:var(--surface-hover);padding:0.65rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line);margin-top:0.35rem">
            <span class="k">Среднее DS18B20</span>
            <span class="v tabular" id="sensorsDsAvg" style="font-weight:600">—</span>
          </div>
        </section>

  
        <section class="card backup span2" id="backupCard" hidden>
          <div class="card-header">
            <h2 class="card-title" style="color:var(--warn)">${T.icon('alert')}<span>Аварийный режим управления (Sensor backup)</span></h2>
          </div>
          <div class="banner warn" style="margin:0.25rem 0 0.75rem" id="backupBanner"></div>
          <div class="grid" style="grid-template-columns:repeat(auto-fit, minmax(200px, 1fr));gap:1rem">
            <div style="background:var(--surface-hover);padding:0.85rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line)">
              <div class="label" style="font-size:0.75rem;color:var(--muted);text-transform:uppercase;font-weight:700">Текущая фаза</div>
              <div class="value tabular" id="backupPhase" style="font-size:1.35rem;font-weight:700;color:var(--fg);margin:0.25rem 0">—</div>
              <div class="sub tabular" id="backupElapsed" style="font-size:0.82rem;color:var(--muted)">прошло 00:00:00</div>
            </div>
            <div style="background:var(--surface-hover);padding:0.85rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line)">
              <div class="label" style="font-size:0.75rem;color:var(--muted);text-transform:uppercase;font-weight:700">Осталось в фазе</div>
              <div class="value tabular" id="backupRemaining" style="font-size:1.35rem;font-weight:700;color:var(--warn);margin:0.25rem 0">—</div>
              <div class="sub tabular" id="backupDuration" style="font-size:0.82rem;color:var(--muted)">из 00:00:00</div>
            </div>
          </div>
          <div class="row small" id="backupReason" style="margin-top:0.75rem;color:var(--muted);line-height:1.45">—</div>
          <div class="row small" id="backupCycles" style="color:var(--faint);line-height:1.45;margin-top:0.25rem"></div>
        </section>
      </div>`;

    if (T.state.last) live(T.state.last);
    timer = setInterval(() => { if (T.state.last) live(T.state.last); }, 10000);

  }

  function unmount() {
    clearInterval(timer); timer = null;
    root = null;
  }

  T.register('sensors', { mount, unmount, live });
})();

// ---- system.js ----
'use strict';
// Страница «Система» (UI 3.x): время, сеть, прошивка, OTA, опасная зона.
// Диагностика датчиков со «Системы» убрана (дублировала карточку датчика) —
// счётчики неисправностей показывает страница «Датчики».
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

    const db = q('diagBadge');
    if (db) {
      if (!sy.nvsHealthy) {
        db.className = 'badge safe';
        T.setText(db, 'NVS СБОЙ');
      } else {
        db.className = 'badge normal';
        T.setText(db, 'НОРМА');
      }
    }

    // [UI 3.3.4/3.7.15] Ссылка .local — при реально включённом mDNS:
    // mdnsUrl пуст при TH_MDNS_USE=0 (ESP8266), и строка не должна
    // рекламировать адрес, который не резолвится. Поле имени скрыто
    // по тому же признаку (wifiHostRow ниже).
    // mdnsUrl есть в /api/wifi (wifiInfo), а имя хоста передаётся
    // и в snapshot (wf.mdns / sy.mdns).
    const host = wf.mdns || wg.mdns || (sy && sy.mdns) || '';
    const hasMdns = wg.mdnsUrl !== undefined ? !!wg.mdnsUrl : (host !== '');
    const mdns = (hasMdns && host) ? host : '';
    T.setText(q('wifiNet'), wf.connected
      ? `${wf.ip || '—'}${mdns ? ` · http://${mdns}.local` : ''}`
      : '—');

    const apRow = q('apRow');
    if (apRow) {
      apRow.hidden = !wg.apActive;
      if (wg.apActive) T.setText(q('apInfo'), wg.apSsid + ' ' + String.fromCharCode(0x2192) + ' ' + wg.apIp);
    }
    const isAp = !!(wg.apActive && location.hostname === wg.apIp);
    const wc = q('wifiCard');
    if (wc) wc.hidden = !isAp;
    const btnChange = q('btnChangeWifi');
    if (btnChange && btnChange.parentElement) {
      btnChange.parentElement.hidden = isAp;
    }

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

    // Диагностика датчиков со «Системы» УДАЛЕНА (находка владельца 19.10.2026:
    // дублировала карточку датчика). Счётчики неисправностей показывает
    // страница «Датчики»: поканальные — в «Подробно» карточки, системные —
    // строкой-предупреждением, и только когда что-то случилось.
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
  // Скан неблокирующий на устройстве: POST /api/wifi/scan отвечает
  // {scanning:true}, пока чип перебирает каналы (на это время точка доступа
  // почти не отвечает — отдельные таймауты опроса нормальны).
  // [AUD-003] Запрос идёт методом POST с токеном: скан меняет состояние
  // радио (останавливает ответы точки доступа, приостанавливает BLE-скан),
  // поэтому он не может быть открытым для любого, кто видит HTTP-порт.
  async function scanWifi() {
    const box = q('scanState');
    T.setText(box, 'Сканирование…');
    let lastErr = '';
    for (let attempt = 0; attempt < 20; attempt++) {
      try {
        const r = await T.post('/api/wifi/scan');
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
        if (e.authCancelled || (e.message && e.message.includes('401'))) {
          T.setText(box, 'Сканирование отменено: требуется ключ доступа');
          return;
        }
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
    st.className = 'banner warn';
    st.style.marginTop = '0.75rem';
    T.setText(st, 'Поднимаем точку доступа…');
    try {
      const r = await T.post('/api/ap/enable');
      if (!r.apActive) {
        st.className = 'banner bad';
        T.setText(st, 'Не удалось поднять точку доступа. Смотрите журнал в Serial.');
        return;
      }
      const ssid = r.apSsid || (wifiInfo && wifiInfo.apSsid) || 'устройства';
      const ip = r.apIp || '192.168.4.1';
      const pass = r.apPassword ? ' (пароль: <b>' + T.esc(r.apPassword) + '</b>)' : '';
      st.innerHTML = 'Настройка сети доступна через точку доступа. Подключитесь к сети <b>«'
        + T.esc(ssid) + '»</b>' + pass + ' и откройте адрес <b>http://' + ip + '</b>.';
      T.toast('Точка доступа поднята: ' + ssid, 'ok');
    } catch (e) {
      st.className = 'banner bad';
      T.setText(st, 'Ошибка: ' + e.message);
    }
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

  // ------------------------------------------------------------------- OTA
  async function openOta() {
    if (!T.getToken()) {
      const v = await T.askToken();
      if (!v) return;
      T.setToken(v);
    }
    try {
      // [AUD-014] 401 обрабатывается так же, как в остальных запросах: токен
      // мог устареть (секрет сменился при обновлении прошивки) — тогда
      // спрашиваем новый и повторяем. Раньше здесь был голый тост
      // «Ошибка: HTTP 401», из-за которого кнопка выглядела нерабочей.
      const r = await T.fetchAuth('/update', { cache: 'no-store' });
      if (r.status === 503) {
        T.toast('Обновление этой прошивки доступно через USB.', 'warn');
        return;
      }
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
      <!-- [RA-008] Поля пароля живут вне <form> (сохранение — JS-обработчиками),
           и браузер помечал это подсказкой в консоли. Форма-владелец скрыта и
           ничего не отправляет: onsubmit всегда false, ассоциация — атрибутом
           form= у самих полей. -->
      <form id="pwForm" onsubmit="return false" hidden></form>
      <div class="grid">
      <section class="card span6">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-system"></use></svg>
            <span>Прошивка и диагностика</span>
          </div>
          <span class="badge normal" id="diagBadge">НОРМА</span>
        </div>
        <div class="kv"><span>Прошивка</span><b id="firmware">—</b></div>
        <div class="kv"><span>Web UI</span><b id="uiVersion">—</b></div>
        <div class="kv"><span>Сборка прошивки</span><b id="buildTime">—</b></div>
        <div class="kv"><span>Uptime</span><b id="uptime">—</b></div>
        <div class="kv"><span>Свободная память</span><b id="heap">—</b></div>
        <div class="kv"><span>Записи в Flash</span><b id="nvsInfo">—</b></div>
      </section>

      <section class="card span6">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-clock"></use></svg>
            <span>Системное время</span>
          </div>
        </div>
        <div class="value sm" id="clockNow" style="font-size: 1.5rem; margin: 0.25rem 0 0.75rem; color: var(--accent); font-family: monospace;">—</div>
        <div class="kv"><span>Источник времени</span><b id="clockSrcName">—</b></div>
        <div class="kv"><span>Последняя синхронизация NTP</span><b id="clockLastNtp">—</b></div>
        <div class="kv"><span>RTC DS3231</span><b id="clockRtc">—</b></div>
        <div class="kv"><span>Смещение относительно UTC</span><b id="clockOffset">—</b></div>
        <div class="banner warn" id="clockWarn" hidden></div>
      </section>

      <section class="card span12">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-wifi"></use></svg>
            <span>Сеть Wi-Fi</span>
          </div>
        </div>
        <div class="netstatus" id="netStatus" data-state="idle">
          <span class="dot"></span><span id="netStatusText">состояние неизвестно</span>
        </div>
        <div class="kv"><span>IP / mDNS</span><b id="wifiNet">—</b></div>
        <div class="kv" id="apRow" hidden><span>Резервная точка</span><b id="apInfo">—</b></div>

        <div id="wifiCard" class="wifi-card-box" hidden>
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
              <input type="password" id="wifiPass" class="netinput" autocomplete="off" form="pwForm"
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
          <div class="btnrow" style="margin-top:0.75rem"><button id="btnWifiSave" class="btn primary">Сохранить и подключиться</button></div>
          <div class="row small" id="wifiSaveState">Настройки сети сохраняются в NVS. Устройство продолжит работать автономно, пока подключается.</div>
        </div>

        <div class="btnrow"><button id="btnChangeWifi" class="btn">Изменить сеть</button></div>
        <div class="row small" id="changeWifiState" hidden></div>
      </section>


      <section class="card span6">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-download"></use></svg>
            <span>Обновление и сервис</span>
          </div>
        </div>
        <div class="btnrow">
          <button id="btnUpdate" class="btn" type="button">Обновить прошивку (OTA)</button>
          <button id="btnExport" class="btn">Скачать данные (JSON)</button>
        </div>
        <div class="row small">Выгрузка содержит настройки, датчики, историю циклов и счётчики
          износа Flash. При прошивке реле принудительно выключается; после установки устройство
          перезагрузится и вернётся к работе само.</div>
      </section>

      <section class="card danger span6">
        <div class="card-header">
          <div class="card-title" style="color: var(--bad);">
            <svg class="card-icon"><use href="#ic-alert"></use></svg>
            <span>Опасная зона</span>
          </div>
        </div>
        <div class="btnrow">
          <button id="btnReboot" class="btn warn">Перезагрузить ESP</button>
          <button id="btnFactory" class="btn bad">Заводские настройки</button>
        </div>
        <div class="row small">Reboot и factory reset выполняются ядром в следующем проходе цикла, а не обработчиком HTTP.</div>
      </section>
      </div>`;

    T.setText(q('uiVersion'), 'v' + T.UI_VERSION);

    q('btnScan').addEventListener('click', scanWifi);
    q('btnWifiSave').addEventListener('click', saveWifi);
    q('btnShowPass').addEventListener('click', togglePassVisibility);
    q('btnChangeWifi').addEventListener('click', changeWifi);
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

  function unmount() { stopWifiPoll(); root = null; }

  T.register('system', { mount, unmount, live });
})();
