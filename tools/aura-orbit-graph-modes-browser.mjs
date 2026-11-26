import assert from 'node:assert/strict';

const SHORT = '/api/graph', LONG = '/api/graph/history';
const home = '#graphdetails', day = '#page5';
const normal = Array.from({ length: 44 }, (_, i) =>
  [i * 300, Math.round(2330 + 13 * Math.sin(i / 4)), 2490, i < 32 ? 2330 : 2335, i % 9 < 4 ? 1 : 0, 1]);
const change = (points, start, end, mode, raw) => points.map((row, i) =>
  i >= start && i <= end ? row.with(5, mode).with(1, raw === undefined ? row[1] : raw) : row);
const backup = change(normal, 12, 23, 2, -12700);
const safe = change(normal, 15, 27, 3);
const safeWithoutTemp = change(normal, 15, 27, 3, null);
const mixed = change(backup, 24, 30, 3);
const relayOnly = normal.map(row => row.with(1, null).with(3, null).with(5, 2));
const hours = Array.from({ length: 72 }, (_, i) => {
  const h = i < 51 ? i : i + 3;
  const mean = Math.round(2300 + 47 * Math.sin(i / 6));
  return i >= 25 && i <= 30 ? [h, 0, 0, 0, 1200, 0] : [h, mean, mean - 5, mean + 11, i % 5 * 490, 1];
});

export async function checkGraphModes({ js, cdp, click, waitFor, visit, viewport, shot, openPage, calls,
  graphs, useBaseline, setDown, frame }) {
  const setHistory = (points, hourly = hours) => {
    graphs[SHORT] = { intervalSec: 300, count: points.length, capacity: 288, points };
    graphs[LONG] = { intervalSec: 3600, count: hourly.length, capacity: 144, hours: hourly };
  };
  const refresh = () => js('refreshPage({ force: true })');
  const bandModes = selector => js(`[...document.querySelectorAll('${selector} .modes5 .mode5')].map(el => el.classList[1])`);
  const getInfo = () => js('document.querySelector("#pointinfo5").innerText');
  const getPaths = name => js(`document.querySelector('#plot5 [stroke="var(--chart-${name})"]')?.getAttribute('d')`);
  const graphCalls = () => calls.filter(([, path]) => path === SHORT || path === LONG).length;
  const ready = selector => waitFor(`!!document.querySelector('${selector} svg[role=img]')`);
  const sizes = [[320, 844], [360, 844], [375, 844], [390, 844], [430, 932], [768, 1024],
    [1024, 1200], [1440, 1600], [1920, 2000], [568, 320], [640, 360], [667, 375], [844, 390], [932, 430],
    [1024, 768], [1200, 1024], [1600, 1440], [2000, 1920]];
  const range = long => click(`[data-range=${long ? 'long' : 'short'}]`);
  const openHome = async () => {
    await click('#graphdetails > summary');
    await ready(home);
  };
  const selectIndex = index => js(`(() => {
    const cursor = document.querySelector('#chartcursor5');
    cursor.value = ${index};
    cursor.dispatchEvent(new Event('input'));
  })()`);
  const clipping = selector => js(`(() => {
    const frame = document.querySelector('${selector} .graphframe5'), svg = frame.querySelector('svg');
    const m = svg.getScreenCTM(), r = frame.getBoundingClientRect(), plot = svg.getBoundingClientRect();
    const labels = [...frame.querySelectorAll('.graphaxis5 span')];
    const grid = [...svg.querySelectorAll('path[stroke="var(--line)"]')];
    const previous = labels.map(el => el.getBoundingClientRect());
    return {
      overflow: document.documentElement.scrollWidth > innerWidth,
      axes: previous.every((tick, i) => {
        const p = grid[i].getPointAtLength(0).matrixTransform(m);
        return tick.left >= r.left - .5 && tick.right < p.x && tick.top >= r.top && tick.bottom <= r.bottom &&
          (!i || previous[i - 1].bottom < tick.top) && Math.abs((tick.top + tick.bottom) / 2 - p.y) < .75;
      }),
      bands: [...svg.querySelectorAll('.modes5 rect')].every(el => {
        const b = el.getBoundingClientRect(), clip = svg.querySelector('clipPath rect').getBBox();
        const top = new DOMPoint(clip.x, clip.y).matrixTransform(m);
        const end = new DOMPoint(clip.x + clip.width, clip.y + clip.height).matrixTransform(m);
        return b.left >= top.x - .05 && b.right <= end.x + .05 && Math.abs(b.top - top.y) < .05 &&
          Math.abs(b.bottom - end.y) < .05 && b.height < plot.height;
      }),
      controls: [...document.querySelectorAll('${selector} .actions5 button, ${selector} #chartcursor5')].every(el => {
        const b = el.getBoundingClientRect();
        return b.left >= 0 && b.right <= innerWidth;
      }),
    };
  })()`);
  const layout = selector => js(`(() => {
    const chart = document.querySelector('${selector} .graphframe5');
    const r = chart.getBoundingClientRect();
    return {
      width: r.width, height: r.height,
      ticks: [...chart.querySelectorAll('.graphaxis5 span')].map(el => [el.textContent, el.style.top]),
      curves: [...chart.querySelectorAll('.curve5')].map(el => el.getAttribute('d')),
      grid: [...chart.querySelectorAll('path[stroke="var(--line)"]')].map(el => el.getAttribute('d')),
    };
  })()`);

  await viewport(1440, 940);
  await cdp('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value: 'reduce' }] });
  setHistory(normal);
  const measures = [];
  for (const baseline of [true, false]) {
    const start = graphCalls();
    useBaseline(baseline);
    await visit('/graph-modes-' + (baseline ? 'before' : 'after'));
    await waitFor('fresh()');
    await openHome();
    assert.deepEqual(await bandModes(home), []);
    const compact = await layout(home);
    if (!baseline) await shot('01-home-normal', home);
    await openPage('graph', false);
    await ready(day);
    assert.deepEqual(await bandModes(day), []);
    measures.push({ compact, full: await layout(day), reads: graphCalls() - start });
  }
  assert.deepEqual(measures[0], measures[1]);
  const sameTemperatureWithModes = change(change(normal, 12, 23, 2), 24, 30, 3);
  setHistory(sameTemperatureWithModes);
  await refresh();
  assert.deepEqual(await layout(day), measures[0].full);
  await openPage('home', false);
  await ready(home);
  assert.deepEqual(await layout(home), measures[0].compact);
  console.log('PASS previous/current domains, tick labels and positions, all curve coordinates, dimensions and graph read counts');

  setHistory(backup);
  await refresh();
  assert.deepEqual(await bandModes(home), ['backup']);
  await shot('02-home-backup', home);
  await openPage('graph', false);
  await ready(day);
  assert.deepEqual(await bandModes(day), ['backup']);
  assert.equal((await getPaths('temperature')).match(/M/g).length, 2);
  assert.match(await getPaths('target'), /H/);
  await shot('03-day-backup-and-recovery', day);

  setHistory(safe);
  await refresh();
  assert.deepEqual(await bandModes(day), ['safe']);
  assert.equal((await getPaths('temperature')).match(/M/g).length, 1);
  await selectIndex(20);
  assert.match(await getInfo(), /23,\d\d °C.*реле.*Защитный режим/s);
  await shot('04-day-safe-with-temperature', day);
  setHistory(safeWithoutTemp);
  await refresh();
  await selectIndex(20);
  assert.match(await getInfo(), /Нет данных.*Уставка.*Защитный режим/s);
  assert.equal((await getPaths('temperature')).match(/M/g).length, 2);
  await shot('05-day-safe-no-temperature', day);

  setHistory(mixed);
  await refresh();
  assert.deepEqual(await bandModes(day), ['backup', 'safe']);
  await shot('06-day-consecutive-modes', day);
  const ticksBeforeSpike = (await layout(day)).ticks;
  setHistory(mixed.map((row, i) => i === 26 ? row.with(1, 4500) : row));
  await refresh();
  assert.deepEqual((await layout(day)).ticks, ticksBeforeSpike);
  assert.deepEqual(await bandModes(day), ['backup', 'safe']);
  setHistory(relayOnly.map(row => row.with(3, 2330)));
  await refresh();
  assert.match(await getPaths('target'), /H/);
  assert.equal(await getPaths('temperature'), undefined);
  assert.equal((await layout(day)).ticks.length, 5);
  setHistory(relayOnly);
  await refresh();
  assert.deepEqual(await bandModes(day), ['backup']);
  assert.equal(await getPaths('temperature'), undefined);
  assert.equal(await getPaths('target'), undefined);
  assert.equal(await js('!!document.querySelector("#page5 .graphaxis5")'), false);
  assert.match(await js('document.querySelector(".graphnodata5").textContent'), /Нет температурных данных/);
  assert.ok(await js('document.querySelector("#plot5 rect[fill=\'var(--chart-relay)\'][opacity=\'0.85\']")'));
  await selectIndex(18);
  assert.match(await getInfo(), /Нет данных.*реле вкл.*Резервное регулирование/s);
  await shot('07-day-no-temperature-or-setpoint', day);

  const pointer = async (index, touch = false) => {
    const p = await js(`(() => {
      const svg = document.querySelector('#plot5');
      const p = new DOMPoint(6 + (750 * ${index} / 43), 100).matrixTransform(svg.getScreenCTM());
      return { x: p.x, y: p.y };
    })()`);
    if (!touch) return cdp('Input.dispatchMouseEvent', { type: 'mouseMoved', ...p });
    await cdp('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 1 });
    await cdp('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [p] });
    await cdp('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
    await cdp('Emulation.setTouchEmulationEnabled', { enabled: false });
  };
  setHistory(mixed);
  await refresh();
  await pointer(16.75);
  assert.match(await getInfo(), /Нет данных.*Резервное регулирование/s);
  await waitFor('document.getElementById("chartcursor5").dataset.time === "4800"');
  await shot('08-day-backup-tooltip', day);
  await viewport(390, 844);
  await pointer(25.75, true);
  assert.match(await getInfo(), /23,\d\d °C.*Защитный режим/s);
  await js('document.getElementById("chartcursor5").focus()');
  await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: 'ArrowLeft', code: 'ArrowLeft', windowsVirtualKeyCode: 37 });
  await cdp('Input.dispatchKeyEvent', { type: 'keyUp', key: 'ArrowLeft', code: 'ArrowLeft', windowsVirtualKeyCode: 37 });
  await waitFor('document.getElementById("chartcursor5").dataset.time === "7200"');

  await viewport(1440, 940);
  await range(true);
  await waitFor('document.querySelector("#page5 .note5")?.textContent.includes("1 час")');
  assert.deepEqual(await bandModes(day), []);
  assert.equal((await getPaths('temperature')).match(/M/g).length, 3);
  assert.equal(await getPaths('target'), undefined);
  await selectIndex(25);
  assert.match(await getInfo(), /Нет данных · 1200 с реле/);
  assert.doesNotMatch(await getInfo(), /Режим/);
  await shot('09-six-days-missing-aggregates', day);
  for (const [width, height] of sizes) {
    await viewport(width, height);
    assert.deepEqual(await clipping(day), { overflow: false, axes: true, bands: true, controls: true },
      `hourly plot at ${width} × ${height}`);
  }
  await range(false);
  await waitFor('!!document.querySelector("#plot5 .mode5.safe")');
  await viewport(390, 844);
  await shot('10-mobile-day', day);
  await click('#theme');
  assert.equal(await js('getComputedStyle(document.querySelector(".modes5 .backup")).opacity'), '0.16');
  await shot('11-light-day', day);
  await click('#theme');
  assert.equal(await js('getComputedStyle(document.querySelector(".modes5 .backup")).opacity'), '0.12');
  await viewport(1440, 940);
  await shot('12-dark-day', day);
  const readsBeforeResize = graphCalls();
  for (const [width, height] of sizes) {
    await viewport(width, height);
    assert.deepEqual(await clipping(day), { overflow: false, axes: true, bands: true, controls: true },
      `daily plot at ${width} × ${height}`);
  }
  assert.equal(graphCalls(), readsBeforeResize);
  await openPage('home', false);
  for (const [width, height] of sizes) {
    await viewport(width, height);
    assert.deepEqual(await clipping(home), { overflow: false, axes: true, bands: true, controls: true },
      `compact plot at ${width} × ${height}`);
  }
  console.log('PASS reference screenshots, known and missing measurements, pointer/touch/keyboard, themes and responsive geometry');

  await viewport(1440, 940);
  const gap = change(change(normal, 12, 14, 2), 24, 28, 2).filter((row, i) => i < 15 || i > 23);
  setHistory(gap);
  await openPage('graph', false);
  await waitFor('document.querySelectorAll("#plot5 .mode5.backup").length === 2');
  assert.deepEqual(await bandModes(day), ['backup', 'backup']);
  assert.equal((await getPaths('temperature')).match(/M/g).length, 2);
  await pointer(18);
  assert.match(await getInfo(), /Пропуск истории.*Нет записи/s);
  const unusual = change(change(normal, 0, 0, 0), 15, 16, 91).map((row, i) => {
    if (i === 15) return row.with(4, null);
    if (i === 43) return row.with(5, 3);
    return row;
  });
  setHistory(unusual);
  await refresh();
  assert.deepEqual(await bandModes(day), ['boot', 'unknown', 'safe']);
  await selectIndex(15);
  assert.match(await getInfo(), /23,\d\d °C.*реле — Нет данных.*Неизвестный режим/s);
  assert.equal(await js('document.querySelector("#plot5 .mode5.safe").tagName'), 'line');
  const retained = await layout(day);
  const retainedModes = await js('document.querySelector("#plot5 .modes5").innerHTML');
  setDown(true);
  await js('window.mockSockets.at(-1).close()');
  await js('transport.sync()');
  await refresh();
  await waitFor('!fresh()', 'offline indicator', 400);
  assert.deepEqual(await layout(day), retained);
  assert.equal(await js('document.querySelector("#plot5 .modes5").innerHTML'), retainedModes);
  setDown(false);
  setHistory(normal.map(row => row.with(4, 0)));
  await js('transport.sync()');
  await refresh();
  await waitFor('fresh()');
  assert.deepEqual(await bandModes(day), []);
  assert.equal((await getPaths('temperature')).match(/M/g).length, 1);
  await openPage('home', false);
  await waitFor('!document.querySelector("#graphdetails .modes5")');
  const normalFrame = { ...frame, r: false, am: false, ol: false, fo: false, seq: 3000 };
  const emit = data => js(`window.mockSockets.at(-1).emit(${JSON.stringify(data)})`);
  await emit(normalFrame);
  await waitFor('liveStatus().autoMode === false');
  assert.deepEqual(await bandModes(home), []);
  const beforeOTA = graphCalls();
  await emit({ ...normalFrame, seq: 3001, ol: true, fo: true, m: 'SAFE MODE' });
  await waitFor('document.body.textContent.includes("Блокировка OTA")');
  assert.deepEqual(await bandModes(home), []);
  assert.equal(graphCalls(), beforeOTA);
  await emit({ ...normalFrame, seq: 3002 });
  const domCounters = async () => {
    await js('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
    await cdp('HeapProfiler.collectGarbage');
    const { documents, jsEventListeners } = await cdp('Memory.getDOMCounters');
    return { documents, jsEventListeners };
  };
  await js('window.retiredGraphPlots = []');
  let warmedUp;
  for (let i = 0; i < 6; i++) {
    await openPage('graph', false);
    await ready(day);
    assert.equal(await js('document.querySelectorAll("#chartcursor5").length'), 1);
    await js('retiredGraphPlots.push(new WeakRef(document.getElementById("plot5")))');
    await openPage('home', false);
    assert.equal(await js('document.querySelectorAll("#chartcursor5").length'), 0);
    if (i === 2) warmedUp = await domCounters();
  }
  assert.deepEqual(await domCounters(), warmedUp);
  assert.equal(await js('retiredGraphPlots.filter(ref => ref.deref()).length'), 0);
  await js('delete window.retiredGraphPlots');
  console.log('PASS gaps, unknown/boot/isolated modes, reconnect, disabled regulation, current OTA and repeated navigation');
}
