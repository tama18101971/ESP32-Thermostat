'use strict';

let graphRange = 'short';
let graphFetched;
const graphRoute = () => graphRange === 'long' ? '/api/graph/history' : '/api/graph';

const GRAPH_Y_PADDING_RATIO = 0.14;
const GRAPH_Y_MIN_THRESHOLD_C = 0.01;
const GRAPH_Y_FLAT_MARGIN_C = 0.005;
const GRAPH_DISCONNECTED_CENTI = -12700;
const GRAPH_MODES = ['boot', 'normal', 'backup', 'safe', 'freeze'];
const GRAPH_MODE_LABELS = {
  boot: 'Запуск', normal: 'Нормальный', backup: 'Резервное регулирование',
  safe: 'Защитный режим', freeze: 'Антизаморозка', unknown: 'Неизвестный режим',
};

const historicalMode = value => Number.isInteger(value) ? GRAPH_MODES[value] ?? 'unknown' : 'unknown';

function graphRows(source, long) {
  if (!Array.isArray(source)) return [];
  const rows = [];
  const limit = long ? 144 : 288;
  // Retain the newest chronological segment and the last record for a duplicate slot.
  let nextTime = Infinity;
  for (let i = source.length - 1; i >= 0 && rows.length < limit; i--) {
    const row = source[i];
    if (!Array.isArray(row) || row.length < 6 || !Number.isInteger(row[0]) || row[0] < 0) continue;
    if (row[0] > nextTime) break;
    if (row[0] === nextTime) continue;
    rows.push(row);
    nextTime = row[0];
  }
  return rows.reverse();
}

function graphRelayTotals(rows, long, interval) {
  let on = 0, off = 0, hasData = false;
  if (long) {
    for (const row of rows) {
      const seconds = row[4];
      if (!Number.isInteger(seconds) || seconds < 0 || seconds > 3600) continue;
      on += seconds;
      off += 3600 - seconds;
      hasData = true;
    }
  } else {
    for (let i = 0; i < rows.length - 1; i++) {
      const state = rows[i][4], seconds = rows[i + 1][0] - rows[i][0];
      if ((state !== 0 && state !== 1) || seconds <= 0 || seconds > interval * 1.5) continue;
      if (state) on += seconds;
      else off += seconds;
      hasData = true;
    }
  }
  return hasData ? { on, off } : { on: NaN, off: NaN };
}

function graphRelayTime(seconds) {
  if (!Number.isFinite(seconds)) return '—';
  if (seconds === 0) return '0 мин';
  const minutes = Math.round(seconds / 60);
  if (minutes < 60) return (seconds % 60 ? fmt(seconds / 60, 1) : minutes) + ' мин';
  const hours = Math.floor(minutes / 60), remainder = minutes % 60;
  return hours + ' ч' + (remainder ? ' ' + remainder + ' мин' : '');
}

function graphRelayUsage(source) {
  const { onMinutes, offMinutes } = source?.relayUsage ?? {};
  if (!Number.isInteger(onMinutes) || onMinutes < 0 ||
      !Number.isInteger(offMinutes) || offMinutes < 0 || onMinutes + offMinutes > 1440) return undefined;
  return { on: onMinutes * 60, off: offMinutes * 60 };
}

function graphRelayCards({ on, off }) {
  return stat('Реле включено', graphRelayTime(on), 'hot') + stat('Реле выключено', graphRelayTime(off), 'ice');
}

function usagePeriod(usage) {
  if (!usage) return 'До 24 часов';
  const elapsed = usage.on + usage.off;
  return elapsed === 86400 ? 'Последние 24 часа' : 'С запуска · ' + (elapsed ? graphRelayTime(elapsed) : 'меньше минуты');
}

function graphExtremes(plot, long) {
  const values = column => (long ? plot.rows.filter(r => r[5] === 1).map(r => centi(r[column])) : plot.raw).filter(Number.isFinite);
  return [Math.min(...values(2)), Math.max(...values(3))];
}

function daySummary(source) {
  const daily = graphRelayUsage(source);
  return daily ? `<div class="daily"><span>${usagePeriod(daily)}</span>
    <b class="hot">Вкл. ${graphRelayTime(daily.on)}</b><b class="ice">Выкл. ${graphRelayTime(daily.off)}</b></div>` : '';
}

const centi = value => Number.isInteger(value) && value > -32767 && value <= 32767 &&
  value !== GRAPH_DISCONNECTED_CENTI ? value / 100 : NaN;

function graphValues(rows, long, interval) {
  // Short history is written only on a measuredFresh_ tick, including recovery.
  // The hourly route uses column 5 for temperature presence instead of mode.
  const raw = rows.map(row => !long || row[5] === 1 ? centi(row[1]) : NaN);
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

function buildModeIntervals(rows, interval) {
  const intervals = [];
  rows.forEach((row, i) => {
    const mode = historicalMode(row[5]);
    if (mode === 'normal') return;
    // The timestamp is the start of the uptime slot containing the sample.
    const startTime = row[0], endTime = Math.min(startTime + interval, rows[i + 1]?.[0] ?? Infinity);
    const previous = intervals.at(-1);
    if (previous?.mode === mode && previous.endTime === startTime) {
      previous.endTime = endTime;
      previous.sampleCount++;
    } else {
      intervals.push({ startTime, endTime, mode, sampleCount: 1 });
    }
  });
  return intervals;
}

function renderModeIntervals(intervals, timeX, left, right, top, bottom, compact) {
  if (!intervals.length) return '';
  const clip = compact ? 'homeModeClip5' : 'historyModeClip5';
  const shapes = intervals.map(({ startTime, endTime, mode }) => {
    const x = timeX(startTime), width = Math.min(right, timeX(endTime)) - x;
    return width > 0
      ? `<rect class="mode5 ${mode}" x="${x}" y="${top}" width="${width}" height="${bottom - top}"/>`
      : `<line class="mode5 ${mode}" x1="${x}" x2="${x}" y1="${top}" y2="${bottom}"
        vector-effect="non-scaling-stroke" stroke-width="2"/>`;
  }).join('');
  return `<defs><clipPath id="${clip}"><rect x="${left}" y="${top}" width="${right - left}" height="${bottom - top}"/></clipPath></defs>
    <g class="modes5" clip-path="url(#${clip})" aria-hidden="true">${shapes}</g>`;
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

function graphPath(rows, values, x, y, interval, step = false, baseline) {
  let path = '', previous, area = '', start, firstX;
  function endRun() {
    if (previous && !step && Number.isFinite(baseline)) {
      area += path.slice(start) + `V${baseline}H${firstX}Z`;
    }
    previous = undefined;
  }
  const isolated = [];
  rows.forEach((row, i) => {
    const value = values[i];
    if (!Number.isFinite(value)) {
      endRun();
      return;
    }
    if (previous && row[0] - previous.time > interval * 1.5) endRun();
    const px = x(row), py = y(value);
    if (!previous) {
      start = path.length;
      firstX = px;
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
  endRun();
  return { path, isolated, area };
}

function graphPlot(source, long, compact = false) {
  const rows = graphRows(long ? source?.hours : source?.points, long);
  if (!rows.length) return;
  const sampleInterval = source.intervalSec;
  const interval = long ? 1 : Number.isFinite(sampleInterval) && sampleInterval > 0 ? sampleInterval : 300;
  const { raw, display } = graphValues(rows, long, interval);
  const targets = long ? [] : rows.map(row => centi(row[3]));
  const domain = computeTemperatureDomain(display, targets);
  const modeIntervals = long ? [] : buildModeIntervals(rows, interval);
  const modes = [...new Set(modeIntervals.map(({ mode }) => mode))];
  const [width, height, left, right, top, bottom, relayY, axisY, lines] =
    compact ? [390, 143, 6, 376, 14, 105, 115, 137, 3] : [770, 290, 6, 756, 17, 230, 248, 280, 5];
  const start = rows[0][0], span = rows.at(-1)[0] - start;
  const timeX = time => span ? left + (time - start) / span * (right - left) : (left + right) / 2;
  const x = row => timeX(row[0]);
  const shade = compact ? 'dayShade' : 'plotShade';
  let grid = '', axis = '', curves = '';
  if (domain) {
    const { yMin, yMax } = domain;
    const range = yMax - yMin, intervals = lines - 1;
    const y = value => top + (yMax - value) / range * (bottom - top);
    const ticks = Array.from({ length: lines }, (_, i) => yMax - range * i / intervals);
    const decimals = range / intervals >= 0.1 ? 1 : 2;
    let labels = ticks.map(value => fmt(value, decimals));
    if (new Set(labels).size < lines) labels = ticks.map(value => fmt(value, decimals + 1));
    grid = ticks.map(value => `<path d="M${left} ${y(value)}H${right}" stroke="var(--line)"/>`).join('');
    axis = labels.map((label, i) => `<span style="top:${y(ticks[i]) / height * 100}%">${label}°</span>`).join('');
    const line = (data, color, step = false) => {
      const { path, isolated, area } = graphPath(rows, data, x, y, interval, step, bottom);
      if (!path) return '';
      return (area ? `<path d="${area}" fill="url(#${shade})"/>` : '') + `<path class="curve5" d="${path}" stroke="${color}" stroke-width="${step ? 1.25 : 1.35}"
        ${step ? 'stroke-dasharray="6 4"' : ''} fill="none" stroke-linecap="round" stroke-linejoin="round"/>` +
        isolated.map(([px, py]) => `<circle cx="${px}" cy="${py}" r="2.4" fill="${color}"/>`).join('');
    };
    curves = line(display, 'var(--chart-temperature)') +
      (long ? '' : line(targets, 'var(--chart-target)', true));
  }
  const relayWidth = Math.max(1, Math.min(span ? 40 : 10, (right - left) * interval / (span + interval) * .92));
  const relay = rows.map(row => {
    const state = row[4];
    if (long ? !Number.isInteger(state) || state < 0 || state > 3600 : state !== 0 && state !== 1) return '';
    const opacity = long ? Math.min(1, state / 3600) : state === 1 ? .85 : .08;
    const x0 = x(row) - relayWidth / 2;
    const bar = `<rect x="${x0}" y="${relayY}" width="${relayWidth}" height="${compact ? 5 : long ? 11 : 9}"
      rx="${long ? 0 : 1}" fill="var(--chart-relay)" opacity="${opacity}"/>`;
    // A solid baseline keeps short on-times visible at one or two pixels per hour.
    return long && state > 0 ? bar + `<rect x="${x0}" y="${relayY + 9}" width="${relayWidth}" height="2" fill="var(--heat)"/>` : bar;
  }).join('');
  const last = x(rows.at(-1));
  const svg = `<svg ${compact ? '' : 'id="plot5"'} class="${compact ? 'graph' : 'graph5'}" viewBox="0 0 ${width} ${height}"
    preserveAspectRatio="none"
    role="img" aria-label="Температура${long ? '' : ', уставка'}, реле${modes.length ? ' и режимы работы' : ''}">
    <defs><linearGradient id="${shade}" x1="0" x2="0" y1="0" y2="1">
      <stop stop-color="var(--chart-temperature)" stop-opacity=".32"/>
      <stop offset="1" stop-color="var(--chart-temperature)" stop-opacity=".012"/></linearGradient></defs>
    ${renderModeIntervals(modeIntervals, timeX, left, right, top, bottom, compact)}${grid}${curves}${relay}
    <line id="${compact ? 'homeCursor' : 'cursor5'}" x1="${last}" x2="${last}" y1="${top}" y2="${relayY + 8}"
      stroke="var(--muted)" stroke-dasharray="3 5" hidden/>
    </svg>`;
  const chart = `<div class="graphframe5${compact ? ' compact' : ''}" style="aspect-ratio:${width}/${height}">
    ${domain ? `<div class="graphaxis5" aria-hidden="true">${axis}</div>` : ''}
    ${svg}
    <div class="graph-point" id="${compact ? 'homePoint' : 'pointinfo5'}" hidden></div>
    <div class="time-axis" aria-hidden="true">${Array.from({ length: 5 }, (_, i) => {
      const elapsed = Math.round(span * i / 4);
      const label = !span ? (i === 2 ? '—' : '') : long ? elapsed + ' ч' : Math.floor(elapsed / 3600) + ':' + String(Math.floor(elapsed / 60) % 60).padStart(2, '0');
      return `<span>${label}</span>`;
    }).join('')}</div>
    ${domain ? '' : '<p class="graphnodata5">Нет температурных данных</p>'}</div>`;
  return { chart, rows, x, raw, width, left, right, interval, modes };
}

function graphLegend(long, modes) {
  const modeKeys = modes.map(mode =>
    `<span><i class="mode5 ${mode}"></i>${GRAPH_MODE_LABELS[mode]}</span>`).join('');
  return `<div class="legend5 static-legend5"><span><i style="background:var(--chart-temperature)"></i>Температура</span>
    ${long ? '' : '<span><i style="background:none;border-top:2px dashed var(--chart-target)"></i>Уставка</span>'}
    <span><i style="background:var(--chart-relay)"></i>Реле</span>${modeKeys}</div>`;
}

const graphModeNote = 'Цвет отмечает режим в записанных слотах. Точное время переключения неизвестно.';

function graphView() {
  const long = graphRange === 'long';
  const route = graphRoute(), source = required(route);
  const heading = '<h1>Графики</h1>';
  const tabs = `<div class="actions5 ranges" role="group" aria-label="Период графика">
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
  const measuredRelay = long ? undefined : graphRelayUsage(source);
  const relayNote = 'Время реле рассчитано по переключениям с запуска, максимум за 24 часа.';
  if (!plot) {
    const empty = source ? '<p class="empty5">Нет данных для графика.</p>' : loadMessage(route);
    const summaries = measuredRelay
      ? `<h2>${usagePeriod(measuredRelay)}</h2><p class="note5">${relayNote}</p><div class="split5 compactstats5">${graphRelayCards(measuredRelay)}</div>` : '';
    return { html: heading + tabs + empty + summaries + (long ? daySummary(required('/api/graph')) : ''), bind };
  }
  const [min, max] = graphExtremes(plot, long);
  const relayTotals = measuredRelay ?? graphRelayTotals(plot.rows, long, plot.interval);
  const error = failures.get(route);
  return {
    html: `<div class="graph-head">${heading}${tabs}</div>
      <h2>${long ? 'Часовой архив · ' + plot.rows.length + ' из 144 ч' : usagePeriod(measuredRelay)}</h2>
      ${graphLegend(long, plot.modes)}
      <div class="plot5">${plot.chart}<input class="range5" id="chartcursor5" aria-label="Выбрать точку графика"
      type="range" min="0" max="${plot.rows.length - 1}" value="${plot.rows.length - 1}">
      </div>
      <div class="split5 compactstats5 graph-summary5">${stat('Минимум', deg(min))}${stat('Максимум', deg(max))}
      ${graphRelayCards(relayTotals)}</div>
      <p class="note5">${long ? 'Средняя температура за час. Яркость полосы показывает долю часа с включённым реле. Итоги по сохранённым часам.' :
        'Шаг 5 минут. ' + (measuredRelay ? relayNote : 'Время реле оценено по соседним точкам.')}
        ${plot.modes.length ? graphModeNote : ''}</p>
      ${error ? loadMessage(route) : ''}
      ${long ? daySummary(required('/api/graph')) : ''}
      <button class="back" data-page5="history">История циклов ›</button>`,
    bind,
  };
}

function bindGraph(plot, long, selectedTime, compact = false) {
  const cursor = $(compact ? 'homeRange' : 'chartcursor5');
  const svg = compact ? $('graphDetail').querySelector('svg') : $('plot5');
  const marker = $(compact ? 'homeCursor' : 'cursor5'), info = $(compact ? 'homePoint' : 'pointinfo5');
  const clock = liveStatus();
  const first = plot.rows[0][0], span = plot.rows.at(-1)[0] - first;
  if (fresh() && clock.clock.valid) {
    svg.parentElement.querySelectorAll('.time-axis span').forEach((label, index) => {
      if (!span && index !== 2) return;
      const t = first + Math.round(index * span / 4);
      const stamp = long ? clock.clock.graphTimeKnown && at((clock.clock.graphBaseEpochHour + t) * 3600, 0)
        : at(clock.clock.epochUtc - (clock.system.uptimeSeconds - t), clock.clock.utcOffsetMin);
      if (stamp && stamp !== '—') label.textContent = long && span >= 72 ? stamp.slice(8, 10) + '.' + stamp.slice(5, 7) : stamp.slice(11, 16);
    });
  }
  const moveCursor = x => {
    marker.setAttribute('x1', x);
    marker.setAttribute('x2', x);
  };
  const select = () => {
    const index = Number(cursor.value), sample = plot.rows[index], x = plot.x(sample);
    cursor.dataset.time = sample[0];
    moveCursor(x);
    const s = liveStatus();
    const epoch = long && s.clock.graphTimeKnown && s.clock.graphBaseEpochHour
      ? (s.clock.graphBaseEpochHour + sample[0]) * 3600
      : !long && s.clock.valid ? s.clock.epochUtc - (s.system.uptimeSeconds - sample[0]) : null;
    const stamp = Number.isFinite(epoch) && epoch > 0 && s.clock.valid && fresh() ? at(epoch, long ? 0 : s.clock.utcOffsetMin) : '—';
    const note = stamp !== '—'
      ? stamp.slice(8, 10) + '.' + stamp.slice(5, 7) + ' · ' + stamp.slice(11, 16)
      : long ? 'Час ' + sample[0] : '+' + (sample[0] - plot.rows[0][0]) / 60 + ' мин';
    const measured = Number.isFinite(plot.raw[index]) ? deg(plot.raw[index]) : 'Нет данных';
    const relay = long ? Number.isInteger(sample[4]) && sample[4] >= 0 && sample[4] <= 3600 ? `Вкл. ${graphRelayTime(sample[4])} · выкл. ${graphRelayTime(3600 - sample[4])}` : 'Реле — Нет данных'
      : 'реле ' +
        (sample[4] === 1 ? 'вкл.' : sample[4] === 0 ? 'выкл.' : '— Нет данных');
    const target = long ? '' : `<span>Уставка ${deg(centi(sample[3]))}</span>`;
    const mode = long ? '' : ' · ' + GRAPH_MODE_LABELS[historicalMode(sample[5])];
    const hour = long && sample[5] === 1 ? `<span>Мин. ${deg(centi(sample[2]))} · макс. ${deg(centi(sample[3]))}</span>` : '';
    info.innerHTML = `<span>${escapeHTML(note)}</span> <strong>${measured}</strong> ${target}
      <div>${relay}${mode}</div> ${hour}`;
    cursor.setAttribute('aria-valuetext', info.textContent);
  };
  let dismiss;
  const reveal = open => {
    clearTimeout(dismiss);
    marker.toggleAttribute('hidden', !open);
    info.hidden = !open;
    if (open) info.classList.toggle('below', svg.getBoundingClientRect().top < info.offsetHeight + 8);
  };
  const dismissLater = () => { dismiss = setTimeout(() => reveal(false), 5000); };
  cursor.oninput = () => { select(); reveal(true); dismissLater(); };
  if (Number.isFinite(selectedTime)) {
    const index = plot.rows.findIndex(row => row[0] >= selectedTime);
    if (index >= 0) cursor.value = index;
  }
  select();
  const selectPointer = event => {
    const bounds = svg.getBoundingClientRect();
    const x = Math.max(plot.left, Math.min(plot.right, (event.clientX - bounds.left) / bounds.width * plot.width));
    const rows = plot.rows;
    const next = rows.findIndex(row => plot.x(row) > x);
    let index = next < 0 ? rows.length - 1 : Math.max(0, next - 1);
    if (next > 0) {
      const start = plot.x(rows[index]), end = plot.x(rows[next]);
      const gap = rows[next][0] - rows[index][0];
      if (gap > plot.interval * 1.5 && x >= start + (end - start) * plot.interval / gap) {
        moveCursor(x);
        info.innerHTML = '<span>Пропуск истории</span><strong>Нет записи</strong>';
        return;
      }
      // A shaded slot owns its tooltip. Keep nearest-point selection within ordinary runs.
      if (gap <= plot.interval * 1.5 &&
          (long || [rows[index], rows[next]].every(row => historicalMode(row[5]) === 'normal')) &&
          x - start > end - x) index = next;
    }
    cursor.value = index;
    select();
  };
  cursor.onfocus = () => reveal(true);
  cursor.onblur = () => reveal(false);
  cursor.onkeydown = e => { if (e.key === 'Escape') reveal(false); };
  svg.onpointerleave = e => { if (e.pointerType === 'mouse') reveal(false); };
  svg.onpointercancel = () => reveal(false);
  svg.onpointerdown = svg.onpointermove = e => {
    if (e.pointerType !== 'mouse' && !e.buttons) return;
    selectPointer(e);
    reveal(true);
    if (e.pointerType !== 'mouse') dismissLater();
  };
}

function renderHomeGraph() {
  const source = required('/api/graph');
  const plot = source && graphPlot(source, false, true);
  const measured = graphRelayUsage(source);
  const daily = measured || (plot && graphRelayTotals(plot.rows, false, plot.interval));
  setText('graphPeriod', usagePeriod(measured));
  const error = failures.get('/api/graph');
  const [low, high] = plot ? graphExtremes(plot, false) : [];
  const summary = `<div class="summary-stats">
    ${plot ? `<span>Мин. <b>${deg(low)}</b></span><span>Макс. <b>${deg(high)}</b></span>` : ''}
    ${daily ? `<span>Включено <b class="hot">${graphRelayTime(daily.on)}</b></span>
    <span>Выключено <b class="ice">${graphRelayTime(daily.off)}</b></span>` : ''}</div>`;
  $('graphDetail').innerHTML = (error ? `<p class="note5">${escapeHTML(error)}</p>` : '') +
    (plot ? graphLegend(false, plot.modes) + plot.chart +
      `<input class="home-range" id="homeRange" aria-label="Точка суточного графика" type="range"
        min="0" max="${plot.rows.length - 1}" value="${plot.rows.length - 1}">` :
      `<p class="empty5">${source ? 'Нет записей температуры.' : 'Запрашиваем данные…'}</p>`) + summary + (plot && !measured ? '<small class="note5">Время реле оценено по соседним точкам графика.</small>' : '');
  if (plot) bindGraph(plot, false, undefined, true);
}
