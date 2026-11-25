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