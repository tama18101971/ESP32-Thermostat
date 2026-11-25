import assert from 'node:assert/strict';

const SHORT = '/api/graph', LONG = '/api/graph/history';
const narrow = Array.from({ length: 70 }, (_, i) => {
  const temp = i === 0 ? 2312 : i === 69 ? 2341 : Math.round(2327 + 8 * Math.sin(i / 3) + 4 * Math.sin(i / 11));
  return [i * 300, temp, 2558, 2330, i % 13 < 5 ? 1 : 0, 1];
});
const wide = narrow.map(([time, , , target, relay, mode], i) => {
  const temp = Math.round(2270 + 490 * Math.sin(i / 76 * Math.PI));
  return [time, temp, temp, target, relay, mode];
});
const stepped = narrow.map((row, i) => row.with(3, i < 25 ? 2330 : i < 48 ? 2400 : 2260));
const hourly = Array.from({ length: 96 }, (_, i) => {
  const temp = i === 0 ? 2050 : i === 95 ? 2450 : Math.round(2250 + 94 * Math.sin(i / 7) + 75 * Math.sin(i / 19));
  return [i < 66 ? i : i + 1, temp, temp - 390, temp + 500, (i % 7) * 525, 1];
}).map((row, i) => i >= 34 && i <= 39 ? [row[0], 0, 0, 0, 0, 0] : row);

export async function checkGraphScale({ js, cdp, click, waitFor, visit, viewport, shot, openPage, calls,
  graphs, useBaseline, setDown, frame }) {
  const history = (points = narrow, hours = hourly) => {
    graphs[SHORT] = { count: points.length, capacity: 288, intervalSec: 300, points };
    graphs[LONG] = { count: hours.length, capacity: 144, hours };
  };
  const labels = selector => js(`[...document.querySelectorAll('${selector} .graphaxis5 span')].map(t => t.textContent)`);
  const refresh = (quiet = false) => js(`refreshPage({ quiet: ${quiet}, force: true })`);
  const home = '#graphdetails', full = '#page5';
  const range = long => click(`[data-range=${long ? 'long' : 'short'}]`);
  const ready = selector => waitFor(`!!document.querySelector('${selector} svg[role=img]')`);
  const chartSize = selector => js(`(() => {
    const { width, height } = document.querySelector('${selector} :is(.graphframe5, svg[role=img])').getBoundingClientRect();
    return { width, height };
  })()`);
  const clickHome = async () => {
    await click('#graphdetails > summary');
    await ready(home);
  };
  const cases = [
    ['01-home-narrow', 1440, narrow, 'home'], ['02-home-wide', 1440, wide, 'home'],
    ['03-day-narrow', 1440, narrow, 'short'], ['04-day-setpoint', 1440, stepped, 'short'],
    ['05-six-days', 1440, narrow, 'long'], ['06-mobile-day', 390, stepped, 'short'],
  ];
  const graphCalls = () => calls.filter(([, route]) => route === SHORT || route === LONG).length;
  const oldSizes = new Map();
  const requestCounts = [];
  await cdp('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value: 'reduce' }] });
  for (const before of [true, false]) {
    const startCalls = graphCalls();
    useBaseline(before);
    for (const [name, width, points, period] of cases) {
      history(points);
      await viewport(width, width < 681 ? 844 : 1000);
      await visit(`/graph-scale-${before ? 'before' : 'after'}-${name}`);
      await waitFor(`typeof UI_VERSION !== 'undefined' && UI_VERSION === '${before ? '5.4.0' : '5.4.2'}' && fresh()`);
      const homeCase = period === 'home';
      if (homeCase) await clickHome();
      else {
        await openPage('graph', width < 681);
        await ready(full);
        if (period === 'long') {
          await range(true);
          await ready(full);
        }
      }
      const selector = homeCase ? home : full;
      const size = await chartSize(selector);
      if (before) oldSizes.set(name, size);
      else {
        const old = oldSizes.get(name);
        assert.ok(Math.abs(size.width - old.width) <= 0.1 && Math.abs(size.height - old.height) <= 0.1,
          `${name} size ${JSON.stringify({ old, size })}`);
        const ticks = await labels(selector);
        assert.equal(ticks.length, homeCase ? 3 : 5);
        if (name.endsWith('narrow')) {
          assert.deepEqual([ticks.at(-1), ticks[0]], homeCase ? ['23,1°', '23,5°'] : ['23,08°', '23,45°']);
          if (!homeCase) {
            assert.match(await js(`document.querySelector('#pointinfo5 strong').textContent`), /^23,41 °C/);
            assert.deepEqual(await js(`[...document.querySelectorAll('.compactstats5 .value5')].map(el => el.textContent)`),
              ['23,12 °C', '23,41 °C']);
          }
        }
        if (period === 'long') assert.deepEqual([ticks.at(-1), ticks[0]], ['19,9°', '25,1°']);
      }
      await shot(`${name}-${before ? 'before' : 'after'}`, selector);
    }
    requestCounts.push(graphCalls() - startCalls);
  }
  assert.deepEqual(requestCounts, [7, 7]);
  console.log('PASS six before/after pairs, equal chart dimensions and graph request counts');

  async function checkAxis(selector, count, width) {
    const metrics = await js(`(() => {
      const chart = document.querySelector('${selector} .graphframe5'), bounds = chart.getBoundingClientRect();
      const svg = chart.querySelector('svg'), matrix = svg.getScreenCTM();
      const labels = [...chart.querySelectorAll('.graphaxis5 span')];
      return {
        overflow: document.documentElement.scrollWidth > innerWidth,
        invalidLabels: labels.flatMap((item, i) => {
          const r = item.getBoundingClientRect(), p = svg.children[i].getPointAtLength(0).matrixTransform(matrix);
          const fits = r.left >= bounds.left && r.right < p.x && r.top >= bounds.top && r.bottom <= bounds.bottom &&
            Math.abs((r.top + r.bottom) / 2 - p.y) < 0.75 &&
            (!i || labels[i - 1].getBoundingClientRect().bottom < r.top);
          return fits ? [] : [{ label: item.textContent, x: r.left - bounds.left, y: r.top - bounds.top,
            gap: p.x - r.right, centerOffset: (r.top + r.bottom) / 2 - p.y }];
        }),
        font: parseFloat(getComputedStyle(labels[0]).fontSize),
        invalid: /NaN|Infinity/.test(chart.innerHTML),
      };
    })()`);
    assert.ok(!metrics.invalidLabels.length && !metrics.overflow && !metrics.invalid && metrics.font >= 10,
      `${selector} at ${width}: ${JSON.stringify(metrics)}`);
    assert.equal(new Set(await labels(selector)).size, count);
  }

  history([0, 300, 600].map(time => [time, -5500, -5500, -5500, 0, 1]),
    [0, 1, 2].map(hour => [hour, -5500, -8500, 8000, 900, 1]));
  await visit('/graph-scale-layouts');
  await clickHome();
  async function checkWidths(selector, count) {
    const before = graphCalls();
    for (const width of [320, 360, 390, 430, 768, 1440, 1920]) {
      await viewport(width, 900);
      await checkAxis(selector, count, width);
    }
    assert.equal(graphCalls(), before);
  }
  await checkWidths(home, 3);
  await openPage('graph', false);
  await ready(full);
  await checkWidths(full, 5);
  await range(true);
  await ready(full);
  await checkWidths(full, 5);
  await range(false);
  await ready(full);
  await openPage('home', false);
  console.log('PASS flat negative labels align with all grid lines at 320, 360, 390, 430, 768, 1440 and 1920 px');

  await viewport(390, 844);
  const filtered = narrow.map((row, i) => i === 18 ? row.with(1, 4500) : i === 39 ? row.with(1, -12700) : row);
  history(filtered);
  await refresh();
  assert.deepEqual(await labels(home), ['23,5°', '23,3°', '23,1°']);
  const beforeLive = graphCalls();
  const homeSize = await chartSize(home);
  await waitFor('window.mockSockets.length > 0');
  await js(`window.mockSockets.at(-1).emit(${JSON.stringify({ ...frame, t: 27.81, tf: 27.81, as: 24.4, sp: 24.4, seq: 3000 })})`);
  await waitFor('liveStatus().temperature === 27.81 && liveStatus().schedule.activeSetpoint === 24.4');
  assert.equal(graphCalls(), beforeLive);
  assert.equal((await labels(home))[0], '23,5°');
  const newPoint = [70 * 300, 2720, 2720, 2440, 1, 1];
  history([...filtered, newPoint]);
  await refresh();
  assert.equal((await labels(home))[0], '27,8°');
  assert.deepEqual(await chartSize(home), homeSize);
  await openPage('graph', true);
  await ready(full);
  const fullSize = await chartSize(full);
  const day = await labels(full);
  assert.equal(day[0], '27,8°');
  assert.equal(await js(`document.querySelectorAll('#plot5 .curve5')[0].getAttribute('d').match(/M/g).length`), 2);
  assert.match(await js(`document.querySelectorAll('#plot5 .curve5')[1].getAttribute('d')`), /H[\d.]+ V[\d.]+/);

  await js(`document.querySelector('#chartcursor5').focus({preventScroll:true})`);
  await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: 'ArrowLeft', code: 'ArrowLeft', windowsVirtualKeyCode: 37 });
  await cdp('Input.dispatchKeyEvent', { type: 'keyUp', key: 'ArrowLeft', code: 'ArrowLeft', windowsVirtualKeyCode: 37 });
  await waitFor(`document.querySelector('#chartcursor5').dataset.time === '${69 * 300}'`);
  history([...filtered, newPoint, [71 * 300, 2800, 2800, 2490, 1, 1]]);
  await refresh(true);
  assert.equal(await js(`document.activeElement.id + ':' + document.activeElement.dataset.time`), 'chartcursor5:20700');
  assert.equal((await labels(full))[0], '28,7°');
  assert.deepEqual(await chartSize(full), fullSize);
  for (const input of ['mouse', 'touch']) {
    const points = await js(`(() => {
      const r = document.querySelector('#plot5').getBoundingClientRect();
      return [0.32, 0.54].map(f => ({ x: Math.floor(r.left + r.width * f), y: Math.floor(r.top + r.height / 2) }));
    })()`);
    if (input === 'mouse') await cdp('Input.dispatchMouseEvent', { type: 'mouseMoved', ...points[0] });
    else {
      await cdp('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 1 });
      await cdp('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [points[0]] });
      await cdp('Input.dispatchTouchEvent', { type: 'touchMove', touchPoints: [points[1]] });
      await cdp('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
    }
    const expected = input === 'mouse' ? 23 : 39;
    await waitFor(`Number(document.querySelector('#chartcursor5').value) === ${expected}`, input + ' tooltip');
    assert.match(await js(`document.querySelector('#pointinfo5').textContent`), /Уставка/);
  }

  const beforeTheme = graphCalls();
  await click('#theme');
  assert.equal(await js('document.body.classList.contains("light")'), true);
  assert.equal(graphCalls(), beforeTheme);
  await checkAxis(full, 5, 390);
  await shot('07-mobile-light', full);
  const beforeOffline = await labels(full);
  setDown(true);
  await js('window.mockSockets.at(-1).close()');
  await js('transport.sync()');
  await refresh();
  await waitFor('!fresh()', 'status and WS expire while offline', 400);
  assert.deepEqual(await labels(full), beforeOffline);
  assert.ok(await js('failures.has("/api/graph")'));
  setDown(false);
  await js('transport.sync()');
  await refresh();
  await waitFor('fresh() && !failures.has("/api/graph")');
  await range(true);
  await ready(full);
  assert.equal(await js(`document.querySelectorAll('#plot5 .curve5').length`), 1);
  assert.equal(await js(`document.querySelector('#plot5 .curve5').getAttribute('d').match(/M/g).length`), 3);
  history([], [[0, 0, 0, 0, 0, 0]]);
  await refresh();
  assert.equal(await js(`document.querySelector('#page5 .empty5').textContent`), 'Нет данных для графика.');
  await range(false);
  await waitFor(`document.querySelector('#page5 .empty5')?.textContent === 'Нет данных для графика.'`);
  await openPage('home', true);
  await waitFor(`document.querySelector('#graphDetail .empty5')?.textContent === 'Нет данных.'`);
  console.log('PASS WS-only data, historical setpoint and temperature updates, gaps and spike, keyboard/mouse/touch, theme, outage/recovery, empty state');
}
