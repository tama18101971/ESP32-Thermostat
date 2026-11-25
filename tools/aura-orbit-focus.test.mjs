import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import { runInNewContext } from 'node:vm';

// Evaluate the component from the served bundle without bootstrapping the UI.
const app = readFileSync(new URL('../data32/app.js', import.meta.url), 'utf8');
const start = app.indexOf('const FocusDial = ');
const end = app.indexOf('\nconst pages = ', start);
assert.ok(start >= 0 && end > start);
const { target, advance, geometry } = runInNewContext(app.slice(start, end) + '\nFocusDial;');

const active = 23.3;
const reading = (temperature, center = active, manual = center) => target(temperature, center, manual, true);
const near = (a, b, tolerance = 1e-10) => assert.ok(Math.abs(a - b) < tolerance, `${a} ≈ ${b}`);

function checkFrame(state) {
  const { center, span, delta } = state;
  const drawing = geometry(state);
  assert.ok(span >= 1 - 1e-12);
  assert.ok(Math.abs(delta) < span);
  assert.ok(drawing.min < center + delta && center + delta < drawing.max);
  near((drawing.min + drawing.max) / 2, center);
  assert.ok(drawing.progress > 0 && drawing.progress < 1);
  const angle = (135 + 270 * drawing.progress) * Math.PI / 180;
  near(drawing.temperature[0], 220 + 171 * Math.cos(angle));
  near(drawing.temperature[1], 220 + 171 * Math.sin(angle));
  assert.ok([drawing.min, drawing.max, ...drawing.temperature, ...(drawing.manual || [])].every(Number.isFinite));
  return drawing;
}

test('continuous symmetric span and geometry for small, large and signed errors', () => {
  const cases = [[0, 1], [.01, 1], [.1, 1], [.5, 1.075], [1, 1.65], [3, 3.95], [10, 12], [65, 75.25]];
  for (const [delta, span] of cases) {
    for (const sign of [-1, 1]) {
      const state = reading(active + sign * delta);
      near(state.span, span);
      near(state.delta, sign * delta);
      const drawing = checkFrame(state);
      near(drawing.min, active - span);
      near(drawing.max, active + span);
      if (!delta) assert.deepEqual(Array.from(drawing.temperature, n => Math.round(n)), [220, 49]);
      else assert.equal(Math.sign(drawing.temperature[0] - 220), sign);
    }
  }
  for (const [temperature, span] of [[23.39, 1], [22.7, 1.19], [22, 1.995], [21.1, 3.03], [19.5, 4.87], [16.5, 8.32]]) {
    near(reading(temperature).span, span);
  }
  assert.ok(geometry(reading(-55)).min < -55);
  assert.ok(geometry(reading(125)).max > 125);
  assert.ok(reading(25.0101).span > reading(25.01).span);
});

test('active center is independent of a missing, equal, in-range or out-of-range manual setpoint', () => {
  const automatic = reading(active + .1);
  assert.equal(geometry(automatic).manual, undefined);
  assert.ok(geometry(reading(active + .1, active, active + .01)).manual);
  for (const [manual, outside] of [[10, -1], [30, 1], [active - 1, 0], [active + 1, 0]]) {
    const state = reading(active + .1, active, manual);
    assert.equal(state.center, automatic.center);
    assert.equal(state.span, automatic.span);
    assert.equal(state.delta, automatic.delta);
    const drawing = checkFrame(state);
    assert.equal(drawing.manualOutside, outside);
    assert.equal(Boolean(drawing.manual), !outside);
    if (drawing.manual) near(Math.hypot(drawing.manual[0] - 220, drawing.manual[1] - 220), 204);
  }
  const missing = target(active, active, null, true);
  assert.equal(missing.manualDelta, undefined);
  assert.equal(geometry(missing).manualOutside, 0);
});

test('shared animation weights preserve arc and bounds on sudden temperature and target changes', () => {
  function settle(from, to) {
    let current = from, frames = 0;
    while (current !== to && frames++ < 250) {
      current = advance(current, to, 1000 / 60);
      checkFrame(current);
    }
    assert.equal(current, to);
    return frames;
  }

  const tight = reading(23.39), wide = reading(16.5);
  const expanded = advance(tight, wide, 100);
  const contracted = advance(wide, tight, 100);
  near((expanded.span - tight.span) / (wide.span - tight.span), 1 - Math.exp(-1));
  near((wide.span - contracted.span) / (wide.span - tight.span), 1 - Math.exp(-100 / 320));
  assert.ok(settle(tight, wide) < settle(wide, tight));
  settle(reading(23.39, 10, 29), reading(23.39, 30, 10));
  settle(reading(-55, 30, 30), reading(125, 10, 10));

  const next = reading(23.6, 23.4, 23.5);
  const atStart = advance(tight, next, 0);
  assert.deepEqual(atStart, tight);
  near(advance(tight, next, 115).center, tight.center + (next.center - tight.center) * (1 - Math.exp(-1)));
});

test('retargeting and repeated goals continue from the last frame and settle', () => {
  let current = reading(23.39, active, 23.5);
  const repeated = reading(23.39, active, 23.5);
  assert.equal(advance(current, repeated, 16), repeated);
  for (let i = 0; i < 120; i++) {
    const goal = i % 3 === 0 ? reading(-26, 30, 19) : i % 3 === 1 ? reading(83, 10, 29) : reading(22.95, 23, 23);
    assert.deepEqual(advance(current, goal, 0), current);
    for (const dt of [1, 16, 34, 7]) {
      current = advance(current, goal, dt);
      checkFrame(current);
    }
  }
  const goal = reading(23.39, active, 23.5);
  for (let i = 0; i < 250; i++) current = advance(current, goal, 16);
  assert.equal(current, goal);
});

test('invalid telemetry cannot grow the scale and a valid snapshot can initialize it again', () => {
  for (const value of [NaN, null, undefined, Infinity, -Infinity, '23.3', '']) {
    assert.equal(target(value, active, 20, true), undefined);
    assert.equal(target(active, value, 20, true), undefined);
    assert.equal(target(active, active, value, true).manualDelta, undefined);
  }
  for (const valid of [false, null, undefined, 1, 'true']) assert.equal(target(84, active, 20, valid), undefined);
  assert.equal(target(Number.MAX_VALUE, active, 20, true), undefined);
  assert.equal(target(Number.MAX_VALUE, Number.MAX_VALUE, 20, true), undefined);
  checkFrame(reading(-12.5, 23.3, 19));
});
