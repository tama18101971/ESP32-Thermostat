import assert from 'node:assert/strict';

export async function checkFocus({
  js, cdp, click, waitFor, visit, viewport, shot, openPage, pause, calls, key, clean, wsArchive, setStatus, setReject,
}) {
  const settled = 'focusRequests.active.size === 0';
  const scaleHidden = "$('focus-scale').hasAttribute('hidden')";
  const fillHidden = "$('focus-fill').hasAttribute('hidden')";
  const progress = "parseFloat($('ring').getAttribute('stroke-dasharray'))";
  const current = `(() => {
    const value = id => Number($(id).textContent.replace(',', '.').replace('°', ''));
    const length = $('focus-fill').hasAttribute('hidden') ? 0 : ${progress};
    const start = -Number($('ring').getAttribute('stroke-dashoffset'));
    const fill = !length ? .5 : start < .5 ? start : start + length;
    const path = $('focus-arc');
    const end = path.getPointAtLength(fill * path.getTotalLength());
    const marker = $('focus-temperature').transform.baseVal.getItem(0).matrix;
    return { min: value('focus-min'), max: value('focus-max'), fill, endError: Math.hypot(end.x - marker.e, end.y - marker.f) };
  })()`;
  const last = wsArchive.at(-1);
  let seq = Math.max(...wsArchive.map(frame => frame.seq)) + 1;
  const frame = (overrides = {}) => ({
    ...last, m: 'NORMAL', tv: true, t: 23.39, tf: 23.41, as: 23.3, sp: 23.5,
    r: false, am: true, fo: false, ol: false, sv: 0, se: 1, sc: 1, seq: seq++, ...overrides,
  });
  const emit = value => js(`mockSockets.at(-1).emit(${JSON.stringify(frame(value))})`);
  const sendAndRead = value => js(`(() => {
    mockSockets.at(-1).emit(${JSON.stringify(frame(value))});
    return ${current};
  })()`);
  const setMotion = value => cdp('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value }] });

  async function scaleAt(temperature, active) {
    const span = Math.max(1, .5 + 1.15 * Math.abs(temperature - active));
    await waitFor(`${settled} && !(${scaleHidden})`, 'settled visible temperature scale');
    const view = await js(current);
    assert.ok(Math.abs(view.min - (active - span)) <= .00501, JSON.stringify(view));
    assert.ok(Math.abs(view.max - (active + span)) <= .00501, JSON.stringify(view));
    assert.ok(Math.abs(view.fill - (1 + (temperature - active) / span) / 2) < 1e-9);
    assert.ok(view.endError < .18, `arc/marker distance ${view.endError}`);
  }

  setStatus(clean);
  await viewport(390, 844);
  await visit('/');
  await scaleAt(clean.temperature, clean.schedule.activeSetpoint);
  assert.equal(await js("getComputedStyle($('ring')).strokeDasharray === getComputedStyle($('glowring')).strokeDasharray"), true);
  await js(`${JSON.stringify(wsArchive)}.forEach(value => mockSockets.at(-1).emit(value))`);
  await waitFor('connection === "ws"');
  await scaleAt(last.t, last.as);
  console.log('PASS archived HTTP snapshot and', wsArchive.length, 'archived WS telemetry frames');

  await emit();
  await scaleAt(23.39, 23.3);
  const callsBefore = calls.length;
  const start = await js(current);
  const first = await sendAndRead({ t: 16.5, r: true });
  assert.deepEqual(first, start, 'a telemetry callback does not move the geometry immediately');
  assert.equal(await js("$('reading').firstChild.textContent"), '16,50');
  assert.equal(await js("$('active').textContent"), '23,30 °C');
  assert.equal(await js("$('status').textContent"), 'Нагрев активен');
  await waitFor(`(${current}).min < 22`);
  const expanding = await js(current);
  assert.ok(expanding.min > 14.98 && expanding.endError < .18);
  for (const [t, as] of [[19.5, 27.2], [26.8, 25.6], [37.8, 20], [21.1, 23.3], [-15, 28], [23.39, 23.3]]) {
    const pair = await js(`(() => {
      const before = ${current};
      mockSockets.at(-1).emit(${JSON.stringify(frame({ t, as }))});
      return [before, ${current}];
    })()`);
    assert.deepEqual(pair[0], pair[1], 'retarget from the rendered frame');
    assert.ok(pair[1].endError < .18 && pair[1].fill > 0 && pair[1].fill < 1);
    await pause(46);
  }
  await scaleAt(23.39, 23.3);
  const framesBefore = await js('focusRequests.frames');
  for (let i = 0; i < 4; i++) await emit();
  assert.equal(await js('focusRequests.frames'), framesBefore);
  assert.equal(await js('focusRequests.peak'), 1);
  assert.equal(calls.length, callsBefore, 'dynamic dial does not request HTTP resources');

  await emit({ t: 22 });
  await scaleAt(22, 23.3);
  assert.equal(await js("$('focus-min').textContent + ' ' + $('focus-max').textContent"), '21,30° 25,30°');
  await emit({ t: 23.3, sp: 10 });
  await scaleAt(23.3, 23.3);
  assert.ok(await js(`$('manualPanel').hidden && $('focus-manual').hasAttribute('hidden') &&
    $('focus-manual-outside').hasAttribute('hidden') && $('focus-fill').hasAttribute('hidden')`));
  await emit({ t: 23.3, sp: 30 });
  await scaleAt(23.3, 23.3);
  assert.ok(await js(`$('manualPanel').hidden && $('plus').disabled && $('apply').disabled`));
  await emit({ t: 26, r: true });
  assert.equal(await js("$('status').textContent"), 'Нагрев активен');
  await emit({ t: 19, r: false });
  assert.equal(await js("$('status').textContent"), 'Ожидание нагрева');
  console.log('PASS dynamic expansion, contraction, retargeting, duplicate goals, SVG alignment and zero additional HTTP requests');

  await emit();
  await scaleAt(23.39, 23.3);
  await js(`transport.setToken('${key}')`);
  assert.ok(await js("$('manualPanel').hidden && $('plus').disabled"));
  setStatus({ ...clean, setpoint: 23.5, schedule: { enabled: false, state: 'off', activeSetpoint: 23.5 } });
  await js('transport.sync()');
  await waitFor("!$('plus').disabled");
  await click('#plus');
  assert.equal(await js("$('manual').textContent"), '23,60 °C');
  assert.equal(await js("$('focus-manual').classList.contains('draft')"), true);
  assert.equal(await js("$('active').textContent"), '23,50 °C');
  await scaleAt(23.39, 23.5);
  await click('#cancelManual');
  assert.ok(await js("$('manualConfirm').hidden && $('manual').textContent === '23,50 °C'"));
  await click('#plus');
  setReject(true);
  await click('#apply');
  await waitFor("$('hint').textContent.includes('401') && $('manual').textContent === '23,50 °C'", 'restore confirmed manual value');
  await scaleAt(23.39, 23.5);
  assert.equal(await js("$('focus-manual').classList.contains('draft')"), false);
  setReject(false);
  await js(`transport.setToken('${key}')`);
  await waitFor("!$('plus').disabled");
  await click('#plus');
  await click('#apply');
  await waitFor("$('hint').textContent.includes('значения сверены') && $('manual').textContent === '23,60 °C'");
  await scaleAt(23.39, 23.6);

  setStatus({ ...clean, setpoint: 22, schedule: { enabled: false, state: 'off', activeSetpoint: 22 } });
  await js('transport.sync()');
  await waitFor("$('active').textContent === '22,00 °C' && !$('plus').disabled");
  await click('#plus');
  assert.equal(await js("$('active').textContent"), '22,00 °C');
  await click('#apply');
  await waitFor("$('active').textContent === '22,10 °C' && $('hint').textContent.includes('значения сверены')");
  await scaleAt(23.39, 22.1);
  for (const [sc, as, sp, label] of [[2, 21.5, 21.5, 'Нет времени'], [3, 22.1, 22.1, 'Время не подтверждено'], [1, 24.3, 22.1, 'Активно']]) {
    await emit({ sc, as, sp, cv: 0 });
    assert.equal(await js("$('schedule').textContent"), label);
    await scaleAt(23.39, as);
  }
  await emit({ as: 24.3, sp: 21.9 });
  assert.ok(await js("$('manualPanel').hidden && $('active').textContent === '24,30 °C' && liveStatus().setpoint === 21.9"));
  console.log('PASS draft, confirmed writes, failed command, schedule states/switching and external manual change');

  await emit({ am: false, r: true });
  await scaleAt(23.39, 23.3);
  assert.equal(await js("$('status').textContent"), 'Регулирование отключено');
  assert.equal(await js("document.body.style.getPropertyValue('--rgb')"), '151,160,172');
  const backupFrame = { m: 'SENSOR BACKUP', t: null, tv: false, ph: 'H', pd: 1800, pe: 1080, pr: 720, bv: 1 };
  await emit({ t: 12 }); // Start a new temperature animation before the safety transition.
  await emit(backupFrame);
  assert.ok(await js(`${scaleHidden} && !(${fillHidden}) && ${settled}`));
  assert.equal(await js(progress), .6);
  assert.equal(await js("$('reading').textContent"), '00:12:00');
  assert.equal(await js("$('active').textContent"), '12,00 °C');
  assert.match(await js("$('active-label').textContent"), /Последняя достоверная/);
  await emit({ ...backupFrame, ph: 'C', bs: true, pe: 450, pr: 1350 });
  assert.equal(await js(progress), .25);
  assert.match(await js("$('filtered').textContent"), /Фаза охлаждения · приостановлена/);
  await pause(1050);
  assert.equal(await js("$('reading').textContent"), '00:22:30');
  assert.equal(await js(progress), .25);
  for (const overrides of [{ pd: 0, pe: 0, pr: 0 }, { pd: null }, { ph: undefined }, { pe: -1, pr: 1810 }, { pe: 100, pr: 500 }]) {
    await emit({ ...backupFrame, ...overrides });
    assert.ok(await js(`${scaleHidden} && ${fillHidden} && $('reading').textContent === '—'`));
  }

  for (const [value, label, detail] of [
    [{ m: 'BOOT', tv: false }, 'Инициализация'],
    [{ t: null }, 'Нет измерений'],
    [{ tv: false, t: 125 }, 'Нет измерений'],
    [{ as: null }, 'Ожидание нагрева'],
    [{ sv: 1 }, 'Проверка датчика'],
    [{ m: 'SAFE MODE', tv: false, fo: true }, 'Защитный режим', /SAFE MODE/],
    [{ fo: true }, 'Защитный режим', /^Реле принудительно отключено$/],
    [{ ol: true }, 'Блокировка OTA', /OTA/],
  ]) {
    await emit();
    await emit(value);
    assert.ok(await js(`${scaleHidden} && ${fillHidden} && ${settled}`));
    assert.equal(await js("$('status').textContent"), label);
    if (detail) {
      assert.match(await js("$('filtered').textContent"), detail);
      assert.ok(await js("!!$('reading').querySelector('svg.lockicon')"));
    }
  }
  await emit();
  await scaleAt(23.39, 23.3);
  console.log('PASS disabled, backup progress/suspension, BOOT, invalid input, detector verification, SAFE, forced off and OTA');

  await js("window.focusOriginal = $('focus-scale')");
  for (let i = 0; i < 8; i++) {
    await emit({ t: 14 });
    assert.equal(await js('focusRequests.active.size'), 1);
    await openPage('climate', true);
    assert.equal(await js('focusRequests.active.size'), 0);
    const hiddenLabel = await js("$('focus-min').textContent");
    await emit({ t: 23.65 });
    assert.equal(await js("$('focus-min').textContent"), hiddenLabel);
    await openPage('home', true);
    assert.equal(await js("$('focus-scale') === focusOriginal"), true);
    await scaleAt(23.65, 23.3);
  }
  await emit({ t: 16.5 });
  await setMotion('reduce');
  await waitFor('dialMotion.matches');
  await scaleAt(16.5, 23.3);
  const beforeReduced = await js('focusRequests.frames');
  await emit();
  await scaleAt(23.39, 23.3);
  assert.equal(await js('focusRequests.frames'), beforeReduced);
  await setMotion('no-preference');
  await waitFor('!dialMotion.matches');

  await emit({ t: 5 });
  let windowId, windowResized = false;
  try {
    ({ windowId } = await cdp('Browser.getWindowForTarget'));
    await cdp('Browser.setWindowBounds', { windowId, bounds: { windowState: 'minimized' } });
    windowResized = true;
  } catch { /* Some headless browsers have no native window. */ }
  const minimized = await js('document.hidden');
  if (!minimized) {
    await js(`Object.defineProperty(document, 'hidden', { configurable: true, value: true });
      document.dispatchEvent(new Event('visibilitychange'));`);
  }
  assert.equal(await js('focusRequests.active.size'), 0);
  await emit({ t: 17 });
  assert.equal(await js('focusRequests.active.size'), 0);
  if (windowResized) await cdp('Browser.setWindowBounds', { windowId, bounds: { windowState: 'normal' } });
  if (!minimized) {
    await js(`delete document.hidden; document.dispatchEvent(new Event('visibilitychange'));`);
  }
  await waitFor('!document.hidden');
  await scaleAt(17, 23.3);
  assert.equal(await js('focusRequests.peak'), 1);
  console.log('PASS 8 home/page round trips, one RAF, reduced motion and visibility (' + (minimized ? 'native window' : 'simulated visibilitychange in headless Edge') + ')');

  setStatus({
    ...clean, mode: 'SENSOR BACKUP', temperatureValid: false,
    backup: { ...clean.backup, phase: 'COOLING', phaseDuration: '01:20:00', phaseElapsed: '00:20:00', phaseRemaining: '01:00:00' },
  });
  await waitFor(`connection === 'poll' && $('reading').textContent === '01:00:00'`, 'automatic HTTP fallback during WebSocket silence', 300);
  assert.ok(await js(`${scaleHidden} && !(${fillHidden}) && ${settled}`));
  assert.equal(await js(progress), .25);
  assert.equal(await js("$('active').textContent"), '23,39 °C');
  await emit();
  assert.equal(await js('connection'), 'ws');
  await scaleAt(23.39, 23.3);
  console.log('PASS automatic HTTP fallback with backup time strings and WebSocket recovery');

  await setMotion('reduce');
  await waitFor('dialMotion.matches');
  const widths = [320, 360, 375, 390, 430, 768, 1024, 1440, 1920];
  const layout = `(() => {
    const rect = id => $(id).getBoundingClientRect();
    const range = document.createRange();
    range.selectNodeContents($('reading'));
    const number = range.getBoundingClientRect();
    const dial = rect('focus-dial'), a = rect('focus-min'), b = rect('focus-max'), marker = rect('focus-temperature');
    const overlap = (a, b) => a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
    return {
      overflow: document.documentElement.scrollWidth,
      height: dial.height,
      buttons: Math.min(rect('plus').width, rect('plus').height, rect('minus').width, rect('minus').height),
      labelsFit: a.right < b.left && [a, b].every(label => [label.left, label.right].every(x =>
        Math.hypot(x - dial.left - dial.width / 2, label.bottom - dial.top - dial.height / 2) < dial.width * .485)),
      numbersFit: number.left >= dial.left && number.right <= dial.right && !overlap(number, marker),
    };
  })()`;
  for (const width of widths) {
    for (const height of [Math.round(width * 1.4), Math.round(width * .57)]) {
      await viewport(width, height);
      await emit({ t: 23.3, sp: 23.3, sc: 0, se: 0 });
      const base = await js(layout);
      for (const t of [-55, 125]) {
        await emit({ t, sc: 0, se: 0 });
        const view = await js(layout);
        assert.ok(view.overflow <= width && view.labelsFit && view.numbersFit && view.buttons >= 44, `${width}×${height}, ${t}: ${JSON.stringify(view)}`);
        assert.equal(view.height, base.height);
      }
    }
  }
  await setMotion('no-preference');
  await waitFor('!dialMotion.matches');
  for (const [width, height, t] of [[390, 844, 23.39], [1440, 900, 19.5]]) {
    await viewport(width, height);
    await emit({ t, tf: width === 1440 ? t + .04 : clean.filteredTemperature, r: width === 1440 });
    await scaleAt(t, 23.3);
    if (await js("document.body.classList.contains('light')")) {
      await click('#theme');
      await pause(400);
    }
    await shot('focus-dark-' + width);
    await click('#theme');
    await pause(400);
    await shot('focus-light-' + width);
  }
  console.log('PASS 18 portrait/landscape layouts, 320–1920 px, large signed temperatures and both themes');
}
