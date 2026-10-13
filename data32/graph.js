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
      if (p[1] > -1000) { tmin = Math.min(tmin, p[1]); tmax = Math.max(tmax, p[1]); }
      if (p[2] > -1000) { tmin = Math.min(tmin, p[2]); tmax = Math.max(tmax, p[2]); }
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
      if (range === '6d') {
        // «6 сут»: геометрия в локальных epoch-секундах, меткам нужна
        // UTC-эпоха (dateStr/timeStr добавят смещение сами). Даты слева и в
        // середине, время — у правого (текущего) края.
        const off = T.state.clock.offsetMin * 60;
        const A = t0 - off, B = t1 - off;
        g.fillText(T.dateStr(A).slice(0, 5), padL, h - padB + 4);
        g.fillText(T.dateStr(Math.round((A + B) / 2)).slice(0, 5), padL + iw / 2, h - padB + 4);
        g.fillText(T.timeStr(B).slice(0, 5), w - padR, h - padB + 4);
      } else {
        g.fillText(T.timeStr(t0).slice(0, 5), padL, h - padB + 4);
        g.fillText(T.timeStr(t1).slice(0, 5), w - padR, h - padB + 4);
        if (T.dateStr(t0) !== T.dateStr(t1)) {
          g.fillText(T.dateStr(Math.round((t0 + t1) / 2)).slice(0, 5), padL + iw / 2, h - padB + 4);
        }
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
    line(1, C('--raw'), 1.5);
    line(2, C('--filt'), 2.2);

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
    // последняя точка), живая точка «сейчас» — поверх, цветом --filt.
    const lastP = liveP[5] === 2 ? pts[pts.length - 2] : liveP;
    const drawDot = (p) => {
      // В «6 сут» слот filtered пуст — якорь точек берём по последней
      // реально нарисованной линии (в «24 ч» это по-прежнему filtered).
      const yv = p[2] > -1000 ? p[2] : p[1];
      g.fillStyle = p[4] ? C('--heat') : C('--filt');
      g.beginPath(); g.arc(X(p[0]), Y(yv), 3.2, 0, Math.PI * 2); g.fill();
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
    // одну среднюю сырую температуру — уставки, filtered и реле в «6 сут» нет.
    for (const id of ['legFilt', 'legSetp', 'legRel']) {
      const el = q(id);
      if (el) el.hidden = (range === '6d');
    }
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
          <span id="legRaw"><i class="l-raw"></i>температура</span>
          <span id="legFilt"><i class="l-filt"></i>filtered</span>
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
