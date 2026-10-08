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
      T.setText(el, `6 сут · агрегаты по часам из Flash · доступно ${(hours || []).length} ч · шаг 1 ч`);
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
      g.fillText(T.timeStr(t0).slice(0, 5), padL, h - padB + 4);
      g.fillText(T.timeStr(t1).slice(0, 5), w - padR, h - padB + 4);
      if (range === '24h' && T.dateStr(t0) !== T.dateStr(t1)) {
        g.fillText(T.dateStr(Math.round((t0 + t1) / 2)).slice(0, 5), padL + iw / 2, h - padB + 4);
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
    g.fillStyle = lastP[4] ? C('--heat') : C('--filt');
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
    q('range24').setAttribute('aria-pressed', r === '24h' ? 'true' : 'false');
    q('range6d').classList.toggle('on', r === '6d');
    q('range6d').setAttribute('aria-pressed', r === '6d' ? 'true' : 'false');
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
          <span><i class="l-raw"></i>температура</span>
          <span><i class="l-filt"></i>filtered</span>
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
