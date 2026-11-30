import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';

const scope = vm.createContext({ fmt: (value, decimals) => value.toFixed(decimals) });
vm.runInContext(readFileSync(new URL('../data32/graph.js', import.meta.url), 'utf8'), scope);
const current = vm.runInContext('({ graphRows, graphValues, graphPlot, centi, computeTemperatureDomain })', scope);
const { buildModeIntervals, historicalMode } = vm.runInContext('({ buildModeIntervals, historicalMode })', scope);
const sample = (time, mode, raw = 2340, setpoint = 2330, relay = 0) => [time, raw, 2515, setpoint, relay, mode];
const bands = points => JSON.parse(JSON.stringify(buildModeIntervals(current.graphRows(points, false), 300)));
const plot = (points, compact = false) => current.graphPlot({ intervalSec: 300, points }, false, compact);
const interval = (startTime, endTime, mode, sampleCount = 1) => ({ startTime, endTime, mode, sampleCount });
const curve = (chart, name) => chart.match(new RegExp(`class="curve5" d="([^"]*)" stroke="var\\(--chart-${name}\\)"`))?.[1];

test('relay cards use firmware totals even when there are no temperature points', () => {
  const render = vm.runInNewContext(
    readFileSync(new URL('../data32/graph.js', import.meta.url), 'utf8') + '\n graphView().html',
    {
      required: () => ({ points: [], relayUsage: { onMinutes: 955, offMinutes: 485 } }),
      title: () => '', $: () => null,
      stat: (label, value) => `${label} ${value}`,
    },
  );
  assert.match(render, /Нет данных для графика/);
  assert.match(render, /Реле включено 15 ч 55 мин/);
  assert.match(render, /Реле выключено 8 ч 5 мин/);
});

test('modes use fixed numeric firmware codes; unexpected values are neutral', () => {
  assert.deepEqual([0, 1, 2, 3].map(historicalMode), ['boot', 'normal', 'backup', 'safe']);
  for (const mode of [97, -1, null, NaN, undefined, '2']) assert.equal(historicalMode(mode), 'unknown');
  assert.deepEqual(bands([sample(0, 1), sample(300, 1)]), []);
  assert.equal(plot([]), undefined);
});

test('contiguous slots form one band with separate transitions, gaps and edge slots', () => {
  const points = [[0, 2], [300, 2], [600, 3], [900, 3], [1200, 1], [1500, 2],
    [2100, 2], [2400, 0], [2700, 93], [3000, 3]].map(([t, m]) => sample(t, m));
  assert.deepEqual(bands(points), [interval(0, 600, 'backup', 2), interval(600, 1200, 'safe', 2),
    interval(1500, 1800, 'backup'), interval(2100, 2400, 'backup'), interval(2400, 2700, 'boot'),
    interval(2700, 3000, 'unknown'), interval(3000, 3300, 'safe')]);
  for (const compact of [false, true]) {
    const chart = plot(points, compact).chart;
    assert.equal(chart.match(/<rect class="mode5/g).length, 6);
    assert.match(chart, /<line class="mode5 safe"/);
    assert.ok(chart.indexOf('class="modes5"') < chart.indexOf('stroke="var(--line)"'));
  }
  const singleton = plot([sample(0, 2, 2340, null)]).chart;
  assert.match(singleton, /<line class="mode5 backup" x1="381"/);
  assert.equal(new Set(singleton.match(/\d+\.\d+°/g)).size, 5);
});

test('duplicate timestamps use the last record and decreasing timestamps start a fresh run', () => {
  const points = Object.freeze([sample(0, 2), sample(300, 3), sample(300, 2),
    sample(900, 1), sample(600, 0), sample(900, 1)].map(Object.freeze));
  assert.deepEqual(bands(points.slice(0, 4)), [interval(0, 600, 'backup', 2)]);
  assert.deepEqual(bands(points), [interval(600, 900, 'boot')]);
  assert.equal(points[1][5], 3);
});

test('valid temperatures survive mode changes and invalid values never enter the display', () => {
  const invalid = [null, undefined, NaN, Infinity, '2340', -12700, -32768, -32767, 32768];
  assert.ok(invalid.map(current.centi).every(Number.isNaN));
  const points = [sample(0, 0, 2310), sample(300, 2, 2320), sample(600, 2, -12700, 2330, 1),
    sample(900, 3, null), sample(1200, 3, 2340, 2330, 1), sample(1500, 93, 2345),
    sample(2100, 1, 2350, 2330, null)];
  const { chart, raw } = plot(points);
  assert.deepEqual(Array.from(raw), [23.1, 23.2, NaN, NaN, 23.4, 23.45, 23.5]);
  assert.equal(curve(chart, 'temperature').match(/M/g).length, 3);
  assert.equal(curve(chart, 'temperature').match(/C/g).length, 2);
  assert.equal(chart.match(/fill="var\(--chart-relay\)" opacity="0.85"/g).length, 2);
  assert.equal(chart.match(/fill="var\(--chart-relay\)"/g).length, 6);
  assert.match(curve(chart, 'target'), /H/);
});

test('records with no temperature keep available setpoints, modes and relay without a fictional axis', () => {
  const points = [sample(0, 2, -12700), sample(300, 2, null, 2330, 1), sample(600, 2, -32768)];
  for (const compact of [false, true]) {
    const targets = plot(points, compact).chart;
    assert.doesNotMatch(targets, /stroke="var\(--chart-temperature\)"|graphnodata5/);
    assert.match(targets, /graphaxis5/);
    assert.match(targets, /stroke="var\(--chart-target\)"/);
    const withoutTargets = plot(points.map(row => row.with(3, null)), compact).chart;
    assert.doesNotMatch(withoutTargets, /graphaxis5|curve5|NaN|Infinity/);
    assert.match(withoutTargets, /Нет температурных данных/);
    assert.match(withoutTargets, /class="mode5 backup"/);
    assert.equal(withoutTargets.match(/fill="var\(--chart-relay\)"/g).length, 3);
  }
});

test('hourly means obey hasData, preserve missing hours and keep relay seconds without mode bands', () => {
  const hours = [[0, 2200, 2150, 2250, 0, 1], [1, 0, 0, 0, 1230, 0], [2, 2350, 2200, 2400, 3600, 1],
    [4, 2300, 2210, 2360, 478, 1]];
  const { chart, raw } = current.graphPlot({ hours }, true);
  assert.deepEqual(Array.from(raw), [22, NaN, 23.5, 23]);
  assert.equal(curve(chart, 'temperature').match(/M/g).length, 3);
  assert.doesNotMatch(chart, /modes5|chart-target|NaN|Infinity/);
  assert.match(chart, /opacity="0.3416666666666667"/);
  const relayOnly = current.graphPlot({ hours: [hours[1]] }, true).chart;
  assert.match(relayOnly, /Нет температурных данных/);
  assert.doesNotMatch(relayOnly, /graphaxis5|modes5/);
});

test('mode metadata preserves autoscale, all curve and tick coordinates, and filtering', () => {
  // Mode metadata and a filtered spike must not change the rendered temperature series.
  const points = [2312, 2315, 4500, 2318, 2320, 2341, -12700, 2344].map((temp, i) =>
    Object.freeze(sample(i * 300, 1, temp, i < 6 ? 2330 : 2335, i % 2)));
  const withModes = points.map((row, i) => Object.freeze(row.with(5, [0, 1, 2, 3, 3, 1, 2, 98][i])));
  const normal = current.graphValues(points, false, 300);
  const colored = current.graphValues(withModes, false, 300);
  assert.deepEqual(colored, normal);
  assert.ok(colored.display[2] < 23.2);
  assert.equal(withModes[2][1], 4500);
  const targets = points.map(row => current.centi(row[3]));
  assert.deepEqual(current.computeTemperatureDomain(normal.display, targets),
    current.computeTemperatureDomain(colored.display, targets));
  for (const compact of [false, true]) {
    const before = plot(points, compact).chart, after = plot(withModes, compact).chart;
    for (const name of ['temperature', 'target']) assert.equal(curve(after, name), curve(before, name));
    const axes = chart => chart.match(/<div class="graphaxis5"[^>]*>(.*?)<\/div>/)?.[1];
    const grid = chart => chart.match(/<path d="[^"]+" stroke="var\(--line\)"\/>/g);
    assert.equal(axes(after), axes(before));
    assert.deepEqual(grid(after), grid(before));
  }
});
