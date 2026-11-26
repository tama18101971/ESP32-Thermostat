import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import vm from 'node:vm';

const scope = vm.createContext({ fmt: (value, decimals) => value.toFixed(decimals) });
vm.runInContext(readFileSync(new URL('../data32/graph.js', import.meta.url), 'utf8'), scope);
const { computeTemperatureDomain, graphPath, graphPlot, graphValues } = vm.runInContext(
  '({ computeTemperatureDomain, graphPath, graphPlot, graphValues })', scope);

function close(actual, expected) {
  assert.ok(Math.abs(actual - expected) < 1e-11, `${actual} differs from ${expected}`);
}

function expectDomain(domain, min, max) {
  assert.ok(domain);
  close(domain.yMin, min);
  close(domain.yMax, max);
}

test('legacy examples and several historical setpoints', () => {
  expectDomain(computeTemperatureDomain([23.12, 23.41], [23.30]), 23.0794, 23.4506);
  expectDomain(computeTemperatureDomain([22.80, 23.20], [24]), 22.632, 24.168);
  expectDomain(computeTemperatureDomain([23, 24], [22]), 21.72, 24.28);
  expectDomain(computeTemperatureDomain([23, 24], [22, 24.5, 23]), 21.65, 24.85);
  expectDomain(computeTemperatureDomain([-12.5, 1.5]), -14.46, 3.46);
  expectDomain(computeTemperatureDomain([20.50, 24.50]), 19.94, 25.06);
});

test('flat, sub-centidegree and exactly one centidegree domains', () => {
  expectDomain(computeTemperatureDomain([23.3, 23.3]), 23.2936, 23.3064);
  expectDomain(computeTemperatureDomain([23.3, 23.30375]), 23.293075, 23.310675);
  expectDomain(computeTemperatureDomain([23.3, 23.31]), 23.2986, 23.3114);
  expectDomain(computeTemperatureDomain([0]), -.0064, .0064);
});

test('empty, invalid, singleton and setpoint-only domains', () => {
  const invalid = [null, undefined, NaN, Infinity, -Infinity, '23', false];
  assert.equal(computeTemperatureDomain([]), null);
  assert.equal(computeTemperatureDomain(invalid, invalid), null);
  expectDomain(computeTemperatureDomain([...invalid, 23.3]), 23.2936, 23.3064);
  expectDomain(computeTemperatureDomain([], [23.3, ...invalid]), 23.2936, 23.3064);
});

test('matches the archived integer algorithm on valid common inputs', () => {
  for (let low = -975; low <= 4000; low += 17) {
    for (const span of [0, 1, 2, 7, 18, 31, 100, 1350]) {
      let min = low, max = low + span;
      const temperature = Object.freeze([min / 100]);
      const setpoints = Object.freeze([max / 100]);
      if (max - min < 1) {
        min -= 0.5;
        max += 0.5;
      }
      const pad = (max - min) * .14;
      expectDomain(computeTemperatureDomain(temperature, setpoints), (min - pad) / 100, (max + pad) / 100);
    }
  }
});

test('short graphs scale the smoothed active source and retain stepped targets on frozen input', () => {
  const points = Object.freeze([2330, 2331, 4500, 2332, 2333, 2334, -12700, 2336].map((t, i) =>
    Object.freeze([i * 300, t, 2558, i < 4 ? 2330 : 2340, i % 2, 1])));
  const { raw, display } = graphValues(points, false, 300);
  assert.equal(raw[0], 23.3);
  assert.ok(display[2] < 23.33);
  assert.ok(Number.isNaN(display[6]));
  for (const compact of [false, true]) {
    const { chart } = graphPlot({ points }, false, compact);
    assert.match(chart, /23\.41°/);
    assert.match(chart, /23\.29°/);
    assert.match(chart, /H[\d.]+ V[\d.]+/);
    assert.doesNotMatch(chart, /NaN|Infinity/);
  }
  assert.equal(points[2][1], 4500);
  const newer = [...points, [2400, 2500, 2558, 2340, 1, 1]];
  assert.match(graphPlot({ points: newer }, false).chart, /25\.2°/);
});

test('hourly graphs omit empty aggregates and hidden extrema and break missing hours', () => {
  const hours = [
    [10, 2050, -5000, 8500, 800, 1], [11, 2120, -5000, 8500, 900, 1],
    [12, 0, 0, 0, 0, 0], [13, 2450, -5000, 8500, 1600, 1],
    [15, 2380, -5000, 8500, 400, 1], [16, null, 0, 0, 0, 1],
  ];
  const { chart } = graphPlot({ hours }, true);
  const curve = chart.match(/class="curve5" d="([^"]+)"/)[1];
  assert.equal(curve.match(/M/g).length, 3);
  assert.equal(curve.match(/C/g).length, 1);
  assert.match(chart, /19\.9°/);
  assert.match(chart, /25\.1°/);
  assert.doesNotMatch(chart, /stroke-dasharray="6 4"|NaN|Infinity/);
});

test('Bezier control points stay between the measured endpoints in both directions', () => {
  const { path } = graphPath([[0], [1], [2]], [20, 25, 19], row => row[0], value => 40 - value, 1);
  let previous = 20;
  for (const curve of path.split('C').slice(1)) {
    const [, first, , second, , end] = curve.trim().split(/\s+/).map(Number);
    const coordinates = [previous, first, second, end];
    assert.deepEqual(coordinates, coordinates.toSorted((a, b) => previous > end ? b - a : a - b));
    previous = end;
  }
  assert.equal(previous, 21);
});

test('invalid telemetry is skipped, valid points remain, and flat labels stay distinct', () => {
  for (const source of [null, {}, { points: 'bad' }, { points: [null, ['300', 0, 2330, 2330, 0, 1]] }]) {
    assert.equal(graphPlot(source, false), undefined);
  }
  const relayOnly = graphPlot({ points: [[0, -32768, 2558, undefined, 0, 1]] }, false);
  assert.ok(relayOnly);
  assert.ok(relayOnly.raw.every(Number.isNaN));
  assert.match(relayOnly.chart, /chart-relay/);
  const partial = graphPlot({ points: [[0, -32768, 2558, null, 0, 1], [300, -32767, 2558, null, 0, 1],
    [600, 2330, 2558, null, 1, 2], [900, 32768, 2558, null, 0, 1]] }, false);
  assert.ok(partial);
  assert.equal(partial.raw.filter(Number.isFinite).length, 1);
  assert.equal(partial.raw[2], 23.3);
  assert.deepEqual(Array.from(partial.modes), ['backup']);
  const { chart } = graphPlot({ points: [[0, 2330, 2330, null, 0, 1]] }, false);
  const labels = chart.match(/\d+\.\d+°/g);
  assert.equal(new Set(labels).size, 5);
  assert.match(chart, /<circle/);
});
