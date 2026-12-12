import assert from 'node:assert/strict';

// Run with node tools/aura-orbit-browser.mjs --winter against the local device fixture.
export async function checkWinter({ js, cdp, click, waitFor, visit, viewport, shot, openPage, status, setLock, frame }) {
  const sync = () => js('transport.sync().then(() => true)');
  const emit = (seq, values) => js(`mockSockets.at(-1).emit(${JSON.stringify({
    ...frame, seq, ce: status.clock.epochUtc, cv: 1, r: false, ...values,
  })})`);
  await viewport(711, 686);
  await visit('/');
  await waitFor('fresh()');
  await openPage('system');
  await waitFor('!!document.querySelector("#clockForm")');
  const setting = () => js('document.querySelector("#winterMode")?.value');
  const choose = value => js(`(() => {
    const select = document.querySelector('#winterMode');
    select.value = '${value}';
    select.dispatchEvent(new Event('input', { bubbles: true }));
    select.dispatchEvent(new Event('change', { bubbles: true }));
  })()`);
  assert.equal(await setting(), 'auto');
  assert.deepEqual(await js('Array.from($("winterMode").options, option => option.text)'),
    ['Автоматически', 'Всегда', 'Выключено']);
  await shot('winter-settings');
  await click('#clockDetails > summary');
  const clockText = () => js('document.querySelector("#clockDetails").innerText');
  for (const present of [true, false, true]) {
    status.clock.rtcPresent = present;
    await sync();
    const text = await clockText();
    assert.equal(text.includes('Останов RTC'), present);
    assert.equal(text.includes('Дрейф RTC'), present);
    assert.match(text, present ? /RTC обнаружен\s+Да/ : /RTC обнаружен\s+Нет/);
    assert.match(text, /Синхронизации SNTP/);
  }
  console.log('PASS clock diagnostics follow RTC presence');

  await openPage('home');
  const time = async (utc, valid = true) => {
    Object.assign(status.clock, { epochUtc: Date.parse(utc + 'Z') / 1000, utcOffsetMin: 180, valid });
    await sync();
  };
  const garland = () => js('!!document.querySelector("#garland")?.getClientRects().length');
  await time('2026-12-14T20:59:59');
  assert.equal(await garland(), false);
  assert.equal(await js('!!$("garland")'), false, 'no decorations allocated outside the season');
  const ticks = () => js(`(() => {
    const style = getComputedStyle($('focus-ticks'));
    return [style.stroke, style.opacity, style.strokeWidth];
  })()`);
  const dark = await ticks();
  await click('#theme');
  const [ink, opacity] = await ticks();
  assert.equal(ink, await js('getComputedStyle($("focus-min")).fill'), 'light ticks use the dial label colour');
  assert.ok(Number(opacity) >= .85, 'light ticks remain legible on the pale rim');
  await click('#theme');
  assert.deepEqual(await ticks(), dark);
  console.log('PASS light dial marks and restoration of the dark dial outside the season');
  await time('2026-12-14T21:00:00');
  assert.equal(await garland(), true, 'Dec 15 in the device time zone');
  await time('2027-01-15T20:59:59');
  assert.equal(await garland(), true);
  await time('2027-01-15T21:00:00');
  assert.equal(await garland(), false, 'Jan 16 in the device time zone');
  await time('2026-12-31T21:00:00', false);
  assert.equal(await garland(), false);
  console.log('PASS winter dates and clock validity');

  await time('2026-12-31T20:56:00');
  await waitFor('!!document.querySelector("#graphDetail svg")');
  const running = group => js(`getComputedStyle(document.querySelector("#winterSky .${group} i")).animationPlayState`);
  assert.equal(await running('snow'), 'running');
  assert.equal(await running('sparks'), 'paused');
  // Sample the rendered bulbs on a controlled timeline, independent of browser frame rate.
  const checkLights = async () => {
    const [start, middle, end] = await js(`(() => {
      const bulbs = [...$('garland').querySelectorAll(':scope > g:first-of-type use')].filter(b => b.getClientRects().length);
      const animations = bulbs.flatMap(b => b.getAnimations());
      const saved = animations.map(a => a.currentTime);
      const frames = [0, 440, 880].map(time => {
        for (const a of animations) a.currentTime = time;
        const brightness = bulbs.map(b => Number(getComputedStyle(b).opacity));
        return {
          peak: brightness.indexOf(Math.max(...brightness)), colors: bulbs.map(b => getComputedStyle(b).color),
          centers: bulbs.map(b => { const r = b.getBoundingClientRect(); return Math.round(r.x + r.width / 2); }),
        };
      });
      animations.forEach((a, i) => a.currentTime = saved[i]);
      return frames;
    })()`);
    assert.ok(start.peak < middle.peak && middle.peak < end.peak, 'the bright crest travels across visible bulbs');
    assert.ok(end.peak - start.peak <= 6, 'the crest advances at most six bulbs in 880 ms');
    assert.notDeepEqual(start.colors, end.colors, 'the bulbs change colour within one second');
    assert.deepEqual(start.centers, middle.centers, 'bulbs stay fixed on the wire');
  };
  for (const [width, height] of [[1440, 900], [711, 686], [390, 844], [320, 740]]) {
    await viewport(width, height);
    assert.equal(await js('document.documentElement.scrollWidth <= innerWidth'), true, 'overflow at ' + width);
    assert.equal(await js('getComputedStyle($("garland")).pointerEvents'), 'none');
    assert.equal(await js('getComputedStyle($("snowcap")).opacity'), '1');
    if (width === 1440 || width === 390) await checkLights();
    await shot('snow-' + width);
  }
  await viewport(390, 844);
  await click('#theme');
  await checkLights();
  await shot('snow-light');
  await click('#theme');
  await viewport(711, 686);
  await emit(1, { r: true });
  assert.equal(await running('snow'), 'paused');
  assert.equal(await running('sparks'), 'running');
  status.relay = true;
  await sync();
  await waitFor('getComputedStyle($("snowcap")).opacity === "0"');
  await checkLights();
  await shot('heat');
  assert.equal(await garland(), true);
  await emit(2, { am: false });
  assert.equal(await garland(), false, 'regulation disabled');
  await emit(3, { tv: false });
  assert.equal(await garland(), false, 'invalid sensor');
  await emit(4, { cv: 0 });
  assert.equal(await garland(), false, 'clock lost');
  await emit(5, {});
  assert.equal(await garland(), true);
  assert.equal(await running('snow'), 'running');

  for (const mode of ['SAFE MODE', 'SENSOR BACKUP', 'FREEZE', 'BOOT']) {
    status.mode = mode;
    await sync();
    assert.equal(await garland(), false, mode);
  }
  status.mode = 'NORMAL';
  setLock(true);
  await sync();
  assert.equal(await garland(), false, 'OTA');
  setLock(false);
  status.relay = false;
  await sync();
  const snowMask = () => js('getComputedStyle($("winterSky")).maskImage');
  const desktopMask = await snowMask();
  const speed = () => js(`(() => {
    const flake = document.querySelector('#winterSky .snow i');
    return $('winterSky').clientHeight * 1.08 / parseFloat(getComputedStyle(flake).animationDuration);
  })()`);
  const desktopSpeed = await speed();
  for (const section of ['climate', 'schedule', 'graph', 'history', 'sensors', 'system', 'wifi', 'ota']) {
    await openPage(section);
    if (section === 'climate') console.log('Mean snow px/s, home and climate:', desktopSpeed, await speed());
    assert.ok(Math.abs(await speed() - desktopSpeed) < .1, section);
    assert.equal(await snowMask(), desktopMask, section);
    assert.equal(await garland(), true, section);
    assert.equal(await running('snow'), 'running');
    assert.ok(await js(`document.querySelectorAll('#winterSky').length === 1 &&
      $('winterSky').clientHeight === innerHeight && getComputedStyle($('winterSky')).pointerEvents === 'none'`), section);
    if (section === 'graph') {
      await waitFor('!!$("plot5")');
      await shot('winter-graph');
    }
  }
  await openPage('home');
  assert.ok(await js('$("winterSky").parentElement.matches(".orbit")'));
  assert.equal(await garland(), true);
  assert.equal(await js('document.querySelectorAll("#garland").length'), 1);
  await viewport(320, 740);
  const mobileMask = await snowMask();
  const mobileSpeed = await speed();
  await openPage('system', true);
  console.log('Mean snow px/s, home and system:', mobileSpeed, await speed());
  assert.ok(Math.abs(await speed() - mobileSpeed) < .1);
  assert.equal(await snowMask(), mobileMask);
  await waitFor('!!$("winterMode")');
  assert.ok(await js(`(() => {
    const select = $('winterMode');
    const width = select.offsetWidth;
    select.style.flex = 'none';
    const natural = select.offsetWidth;
    select.style.removeProperty('flex');
    return document.documentElement.scrollWidth <= innerWidth && width >= natural;
  })()`), 'the longest option fits on a narrow phone');
  await shot('winter-settings-320');
  await choose('off');
  assert.equal(await garland(), false);
  assert.equal(await js('pageDirty'), false);
  await openPage('home', true);
  assert.equal(await garland(), false);
  const reload = async () => {
    const prior = await js('performance.timeOrigin');
    await cdp('Page.reload');
    await waitFor(`performance.timeOrigin !== ${prior} && document.readyState === 'complete' && fresh()`);
  };
  await reload();
  assert.equal(await js('!!$("garland")'), false);
  await openPage('system', true);
  assert.equal(await setting(), 'off');
  await choose('always');
  await time('2027-07-01T10:00:00');
  assert.equal(await garland(), true);
  await openPage('home', true);
  assert.equal(await garland(), true);
  await reload();
  assert.equal(await garland(), true);
  await time('2027-07-01T10:00:00', false);
  assert.equal(await garland(), true, 'always does not depend on clock validity');
  await emit(10, { m: 'SAFE MODE' });
  assert.equal(await garland(), false, 'protection overrides always');
  await time('2027-07-01T10:00:00');
  await openPage('system', true);
  assert.equal(await setting(), 'always');
  await choose('auto');
  await openPage('home', true);
  assert.equal(await garland(), false);
  await time('2027-12-24T10:00:00');
  assert.equal(await garland(), true);
  await cdp('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value: 'reduce' }] });
  assert.equal(await js('getComputedStyle($("winterSky")).display'), 'none');
  assert.equal(await js('$("garland").getAnimations({subtree:true}).length'), 0);
  console.log('PASS snow, heat, protection, navigation, opt-out and reduced motion');
}
