
'use strict';
// Страница «График». Данные грузятся ТОЛЬКО при открытии страницы
// (/api/graph и /api/graph/history), а не на Dashboard.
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
    if (fail) { el.textContent = 'График не обновлён: не удалось получить данные — ' + fail; return; }
    if (range === '6d') {
      el.textContent = `6 сут · агрегаты по часам из Flash · доступно ${(hours || []).length} ч · шаг 1 ч`;
    } else if (!graph.length) {
      el.textContent = '24 ч · шаг 5 мин, из памяти · данных пока нет '
        + '(кольцо живёт только в ОЗУ, после перезагрузки начинается заново)';
    } else {
      const h = graphInterval * graph.length / 3600;
      el.textContent = `24 ч · шаг 5 мин, из памяти · доступно ${h.toFixed(1)} ч`;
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
    const padL = 38, padR = 34, padT = 12, padB = 18;
    const iw = w - padL - padR, ih = h - padT - padB;

    let pts, useEpoch = false;
    if (range === '6d') {
      const n = hours || [];
      if (!n.length) {
        g.fillStyle = C('--muted'); g.font = '12px system-ui'; g.textAlign = 'center';
        g.fillText('история ещё не накоплена (нужен 1 час работы)', w / 2, h / 2);
        return;
      }
      const baseHour = (T.state.last && T.state.last.graphBaseEpochHour) || 0;
      useEpoch = !!(T.state.clock.valid && T.state.last && T.state.last.graphTimeKnown && baseHour);
      pts = n.map((a) => [useEpoch ? (baseHour + a[0]) * 3600 : a[0] * 3600,
                          a[1], a[1], a[1], a[4] > 0 ? 1 : 0, a[5] ? 1 : 0]);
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

    g.fillStyle = C('--bad'); g.globalAlpha = 0.16;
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

    const lastP = pts[pts.length - 1];
    g.fillStyle = lastP[4] ? C('--bad') : C('--filt');
    g.beginPath(); g.arc(X(lastP[0]), Y(lastP[2]), 3.2, 0, Math.PI * 2); g.fill();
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

  function setRange(r) {
    range = r;
    q('range24').classList.toggle('on', r === '24h');
    q('range6d').classList.toggle('on', r === '6d');
    if (r === '6d') loadGraphHistory();
    else { updateHint(); draw(); }
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>График температуры</h2>
        <div class="seg" role="group" aria-label="Период графика">
          <button id="range24" class="segbtn on" type="button">24 ч</button>
          <button id="range6d" class="segbtn" type="button">6 сут</button>
        </div>
        <canvas id="chart" height="240"></canvas>
        <div class="legend">
          <span><i class="l-raw"></i>сырая</span>
          <span><i class="l-filt"></i>температура</span>
          <span><i class="l-setp"></i>уставка</span>
          <span><i class="l-relay"></i>реле</span>
        </div>
        <div class="row small" id="graphHint">—</div>
      </section>`;
    q('range24').addEventListener('click', () => setRange('24h'));
    q('range6d').addEventListener('click', () => setRange('6d'));
    resizeHandler = () => { clearTimeout(root._rt); root._rt = setTimeout(draw, 120); };
    window.addEventListener('resize', resizeHandler);
    updateHint();
    loadGraph();
    timer = setInterval(loadGraph, 30000);
  }

  function live() {
    // Живой кадр двигает правую точку: перерисовываем не чаще раза в 5 с.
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
