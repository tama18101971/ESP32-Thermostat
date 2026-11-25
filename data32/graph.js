'use strict';

let graphRange = 'short';
let graphFetched;
const graphRoute = () => graphRange === 'long' ? '/api/graph/history' : '/api/graph';

const GRAPH_Y_PADDING_RATIO = 0.14;
const GRAPH_Y_MIN_THRESHOLD_C = 0.01;
const GRAPH_Y_FLAT_MARGIN_C = 0.005;
const GRAPH_DISCONNECTED_CENTI = -12700;

function graphRows(source, long) {
  const rows = (Array.isArray(source) ? source : []).filter(row =>
    Array.isArray(row) && row.length >= 6 && Number.isInteger(row[0]) && row[0] >= 0);
  const limit = long ? 144 : 288;
  let first = Math.max(0, rows.length - limit);
  for (let i = first + 1; i < rows.length; i++) {
    if (rows[i][0] <= rows[i - 1][0]) first = i;
  }
  return rows.slice(first);
}

const centi = value => Number.isInteger(value) && value > -32767 && value <= 32767 &&
  value !== GRAPH_DISCONNECTED_CENTI ? value / 100 : NaN;

function graphValues(rows, long, interval) {
  // Both routes put the active-source temperature in column 1 (hourly mean for history).
  const raw = rows.map(row => row[5] === 1 ? centi(row[1]) : NaN);
  if (long) return { raw, display: raw };
  const adjacent = i => i > 0 && i < rows.length - 1 &&
    rows[i][0] - rows[i - 1][0] <= interval * 1.5 &&
    rows[i + 1][0] - rows[i][0] <= interval * 1.5;
  const cleaned = raw.map((current, i) => {
    if (!adjacent(i) || !Number.isFinite(current)) return current;
    const left = raw[i - 1], right = raw[i + 1];
    if (!Number.isFinite(left) || !Number.isFinite(right)) return current;
    const mid = (left + right) / 2;
    const isolated = Math.abs(left - right) <= .25 && Math.abs(current - mid) > .4 &&
      (current - Math.max(left, right) > .3 || Math.min(left, right) - current > .3);
    return isolated ? mid : current;
  });
  const display = cleaned.map((current, i) => adjacent(i) &&
    [current, cleaned[i - 1], cleaned[i + 1]].every(Number.isFinite)
    ? (cleaned[i - 1] + 6 * current + cleaned[i + 1]) / 8 : current);
  return { raw, display };
}

function computeTemperatureDomain(temperatures, setpoints = []) {
  let min = Infinity, max = -Infinity;
  for (const series of [temperatures, setpoints]) {
    for (const value of series) {
      if (!Number.isFinite(value)) continue;
      min = Math.min(min, value);
      max = Math.max(max, value);
    }
  }
  if (min === Infinity) return null;

  // Adjacent centidegrees can subtract to just below 0.01 in binary floating point.
  const tolerance = Number.EPSILON * Math.max(1, Math.abs(min), Math.abs(max));
  if (max - min < GRAPH_Y_MIN_THRESHOLD_C - tolerance) {
    min -= GRAPH_Y_FLAT_MARGIN_C;
    max += GRAPH_Y_FLAT_MARGIN_C;
  }
  const padding = (max - min) * GRAPH_Y_PADDING_RATIO;
  return { yMin: min - padding, yMax: max + padding };
}

function graphPath(rows, values, x, y, interval, step = false) {
  let path = '', previous;
  const isolated = [];
  rows.forEach((row, i) => {
    const value = values[i];
    if (!Number.isFinite(value)) {
      previous = undefined;
      return;
    }
    if (previous && row[0] - previous.time > interval * 1.5) previous = undefined;
    const px = x(row), py = y(value);
    if (!previous) {
      path += `M${px} ${py} `;
      if (!Number.isFinite(values[i + 1]) || rows[i + 1][0] - row[0] > interval * 1.5) isolated.push([px, py]);
    } else if (step) {
      path += `H${px} V${py} `;
    } else {
      const dx = (px - previous.x) / 3, dy = (py - previous.y) * .15;
      path += `C${previous.x + dx} ${previous.y + dy} ${px - dx} ${py - dy} ${px} ${py} `;
    }
    previous = { time: row[0], x: px, y: py };
  });
  return { path, isolated };
}

function graphPlot(source, long, compact = false) {
  const rows = graphRows(long ? source?.hours : source?.points, long);
  if (!rows.length) return;
  const sampleInterval = source.intervalSec;
  const interval = long ? 1 : Number.isFinite(sampleInterval) && sampleInterval > 0 ? sampleInterval : 300;
  const { raw, display } = graphValues(rows, long, interval);
  const targets = long ? [] : rows.map(row => centi(row[3]));
  const domain = computeTemperatureDomain(display, targets);
  if (!domain) return;
  const { yMin, yMax } = domain;
  const [width, height, left, right, top, bottom, relayY, axisY, lines] =
    compact ? [390, 143, 6, 376, 14, 105, 115, 137, 3] : [770, 290, 6, 756, 17, 230, 248, 280, 5];
  const start = rows[0][0], span = rows.at(-1)[0] - start;
  const x = row => span ? left + (row[0] - start) / span * (right - left) : (left + right) / 2;
  const range = yMax - yMin, intervals = lines - 1;
  const y = value => top + (yMax - value) / range * (bottom - top);
  const ticks = Array.from({ length: lines }, (_, i) => yMax - range * i / intervals);
  const decimals = range / intervals >= 0.1 ? 1 : 2;
  let labels = ticks.map(value => fmt(value, decimals));
  if (new Set(labels).size < lines) labels = ticks.map(value => fmt(value, decimals + 1));
  const grid = ticks.map(value => `<path d="M${left} ${y(value)}H${right}" stroke="var(--line)"/>`).join('');
  const axis = labels.map((label, i) => `<span style="top:${y(ticks[i]) / height * 100}%">${label}°</span>`).join('');
  const targetColor = 'var(--chart-target)';
  function line(data, color, step = false) {
    const { path, isolated } = graphPath(rows, data, x, y, interval, step);
    return `<path class="curve5" d="${path}" stroke="${color}" stroke-width="${step ? 1.25 : 1.35}"
      ${step ? 'stroke-dasharray="6 4"' : ''} fill="none" stroke-linecap="round" stroke-linejoin="round"/>` +
      isolated.map(([px, py]) => `<circle cx="${px}" cy="${py}" r="2.4" fill="${color}"/>`).join('');
  }
  const relayWidth = Math.max(1, Math.min(span ? 40 : 10, (right - left) * interval / (span + interval) * .92));
  const relay = rows.map(row => {
    const opacity = long ? Number.isFinite(row[4]) ? Math.max(0, Math.min(1, row[4] / 3600)) : 0
      : row[4] === 1 ? .85 : .08;
    return `<rect x="${x(row) - relayWidth / 2}" y="${relayY}" width="${relayWidth}" height="${compact ? 5 : 9}"
      rx="1" fill="var(--chart-relay)" opacity="${opacity}"/>`;
  }).join('');
  const last = x(rows.at(-1));
  const svg = `<svg ${compact ? '' : 'id="plot5"'} class="${compact ? 'graph' : 'graph5'}" viewBox="0 0 ${width} ${height}"
    preserveAspectRatio="none"
    role="img" aria-label="Температура, ${long ? '' : 'уставка и '}реле">${grid}${line(display, 'var(--chart-temperature)')}
    ${long ? '' : line(targets, targetColor, true)}${relay}
    ${compact ? '' : `<line id="cursor5" x1="${last}" x2="${last}" y1="${top}" y2="257"
      stroke="var(--muted)" stroke-dasharray="3 5"/>`}
    <text x="${left}" y="${axisY}" font-size="12" fill="var(--muted)">0</text>
    <text x="${right}" y="${axisY}" text-anchor="end" font-size="12" fill="var(--muted)">${long ? span + ' ч' : span / 60 + ' мин'}</text>
    </svg>`;
  const chart = `<div class="graphframe5${compact ? ' compact' : ''}" style="aspect-ratio:${width}/${height}">
    <div class="graphaxis5" aria-hidden="true">${axis}</div>${svg}</div>`;
  return { chart, rows, x, raw, width };
}

function graphView() {
  const long = graphRange === 'long';
  const route = graphRoute(), source = required(route);
  const heading = title('04', 'Графики', 'Записанная история терморегулирования.');
  const tabs = `<div class="actions5">
    <button class="btn5" data-range="short" aria-pressed="${!long}">До 24 часов</button>
    <button class="btn5" data-range="long" aria-pressed="${long}">До 6 суток</button></div>`;
  const plot = source && graphPlot(source, long);
  const cursor = $('chartcursor5');
  const selectedTime = cursor && cursor.value !== cursor.max &&
    $('page5').querySelector(`[data-range="${graphRange}"][aria-pressed=true]`) ? Number(cursor.dataset.time) : NaN;
  const bind = () => {
    $('page5').querySelectorAll('[data-range]').forEach(button => button.onclick = () => {
      if (graphRange === button.dataset.range) return;
      graphRange = button.dataset.range;
      pageGeneration++;
      renderPage(true);
      $('page5').querySelector('[aria-pressed=true]')?.focus();
      void refreshPage();
    });
    if (plot) bindGraph(plot, long, selectedTime);
  };
  if (!plot) return { html: heading + tabs + (source ? '<p class="empty5">Нет данных для графика.</p>' : loadMessage(route)), bind };
  const lows = long ? plot.rows.filter(r => r[5] === 1).map(r => centi(r[2])) : plot.raw;
  const highs = long ? plot.rows.filter(r => r[5] === 1).map(r => centi(r[3])) : plot.raw;
  const min = Math.min(...lows.filter(Number.isFinite)), max = Math.max(...highs.filter(Number.isFinite));
  const error = failures.get(route);
  return {
    html: heading + tabs + `<div class="legend5 static-legend5"><span><i style="background:var(--chart-temperature)"></i>Температура</span>
      ${long ? '' : '<span><i style="background:none;border-top:2px dashed var(--chart-target)"></i>Уставка</span>'}
      <span><i style="background:var(--chart-relay)"></i>Реле</span></div>
      <div class="plot5">${plot.chart}<input class="range5" id="chartcursor5" aria-label="Выбрать точку графика"
      type="range" min="0" max="${plot.rows.length - 1}" value="${plot.rows.length - 1}">
      <div id="pointinfo5" class="line5"></div></div>
      <p class="note5">${escapeHTML(source.count)} записей из ${escapeHTML(source.capacity)} ·
      ${long ? '1 час. Температура активного источника усреднена за час. Полоса — доля работы реле за час.' :
        '5 минут. Температура активного источника слегка сглажена. Полоса — состояние реле в точках измерений.'}
      Пропуски сохранены.</p>
      ${error ? loadMessage(route) : ''}
      <div class="split5 section5 compactstats5">${stat('Минимум', deg(min))}${stat('Максимум', deg(max))}</div>`,
    bind,
  };
}

function bindGraph(plot, long, selectedTime) {
  const cursor = $('chartcursor5'), svg = $('plot5');
  const select = () => {
    const index = Number(cursor.value), sample = plot.rows[index], x = plot.x(sample);
    cursor.dataset.time = sample[0];
    $('cursor5').setAttribute('x1', x);
    $('cursor5').setAttribute('x2', x);
    const s = liveStatus();
    const epoch = long && s.clock.graphTimeKnown && s.clock.graphBaseEpochHour
      ? (s.clock.graphBaseEpochHour + sample[0]) * 3600
      : !long && s.clock.valid ? s.clock.epochUtc - (s.system.uptimeSeconds - sample[0]) : null;
    const note = Number.isFinite(epoch) && epoch > 0 && s.clock.valid && fresh()
      ? (long ? at(epoch, 0) : at(epoch, s.clock.utcOffsetMin)).slice(5, 16)
      : long ? 'Час ' + sample[0] : '+' + (sample[0] - plot.rows[0][0]) / 60 + ' мин';
    const measured = deg(plot.raw[index]);
    const relay = long ? unit(sample[4], 'с реле')
      : 'Уставка ' + deg(centi(sample[3])) + ' · реле ' + (sample[4] === 1 ? 'вкл.' : 'выкл.');
    $('pointinfo5').innerHTML = `<span>${escapeHTML(note)}</span><strong>${measured} · ${relay}</strong>`;
  };
  cursor.oninput = select;
  if (Number.isFinite(selectedTime)) {
    const index = plot.rows.findIndex(row => row[0] >= selectedTime);
    if (index >= 0) cursor.value = index;
  }
  select();
  svg.onpointermove = event => {
    if (event.pointerType !== 'mouse' && !event.buttons) return;
    const bounds = svg.getBoundingClientRect();
    const x = (event.clientX - bounds.left) / bounds.width * plot.width;
    const index = plot.rows.reduce((best, row, i) =>
      Math.abs(plot.x(row) - x) < Math.abs(plot.x(plot.rows[best]) - x) ? i : best, 0);
    cursor.value = index;
    select();
  };
}

function renderHomeGraph() {
  const source = required('/api/graph');
  const plot = source && graphPlot(source, false, true);
  $('graphDetail').innerHTML = plot
    ? `<div class="captionline"><strong>Температура</strong><span class="micro">${plot.rows.length} точек · 5 мин</span></div>
       <div class="legend5 static-legend5">
       <span><i style="background:var(--chart-temperature)"></i>Температура</span>
       <span><i style="background:none;border-top:2px dashed var(--chart-target)"></i>Уставка</span>
       <span><i style="background:var(--chart-relay)"></i>Реле</span></div>
       ${plot.chart}<p class="chartnote">Температура активного источника со сглаживанием. Пунктир — уставка.
       Полоса — состояние реле в точках измерений.</p>`
    : `<p class="empty5">${escapeHTML(failures.get('/api/graph') || (source ? 'Нет данных.' : 'Запрашиваем данные…'))}</p>`;
}
