import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

const svgBytes = readFileSync(new URL('../data32/favicon.svg', import.meta.url));
const bootSvg = svgBytes.toString('utf8').trimEnd();
const approved = {
  boot: '#777f89',
  heating: 'rgb(255,173,114)',
  idle: 'rgb(137,201,245)',
  disabled: 'rgb(151,160,172)',
  backup: 'rgb(219,190,111)',
  safe: 'rgb(231,125,140)',
  freeze: 'rgb(145,228,223)',
  initialising: 'rgb(155,165,178)',
  heatingLight: '#b04c14', darkOffline: 'rgb(151,160,172)', otaLight: '#ae4357',
};

export async function checkFavicon({
  js, cdp, click, waitFor, poll, visit, viewport, shot, openPage, calls, iconRequests,
  clean, frame, setDown, setBlockStatus, setStatus,
}) {
  const href = "document.getElementById('orbit-favicon').href";
  const icons = new Map();
  async function expectIcon(state, rounds) {
    const svg = bootSvg.replaceAll(approved.boot, approved[state]);
    await waitFor(`decodeURIComponent(${href}.split(',')[1]) === ${JSON.stringify(svg)}`, state, rounds);
    if (state !== 'boot') assert.equal(await js("document.body.style.getPropertyValue('--accent')"), approved[state]);
    icons.set(state, await js(href));
    assert.equal(await js("document.querySelectorAll('head link[rel=icon]').length"), 2);
  }

  const normal = { ...clean, mode: 'NORMAL', relay: true, temperatureValid: true,
    source: { ...clean.source, active: 'ds18b20' },
    autoMode: true, relayForcedOff: false, relayLatchedNoData: false, stuckVerifying: false };
  setStatus(normal);
  setBlockStatus(true);
  await viewport(960, 760);
  await visit('/');
  await expectIcon('darkOffline');
  await waitFor("!!transport && document.querySelector('#status').textContent === 'Подключение'");
  await js(`window.iconChanges = [];
    new MutationObserver(records => iconChanges.push(...records.map(record => record.oldValue)))
      .observe(document.getElementById('orbit-favicon'), { attributes: true, attributeOldValue: true, attributeFilter: ['href'] });`);

  setBlockStatus(false);
  await js('transport.sync().then(() => true)');
  await expectIcon('heating');
  assert.equal(await js('iconChanges.length'), 1, 'first snapshot goes directly from boot to heating');
  await waitFor("document.querySelector('#apply').disabled");
  const socketCount = await js('mockSockets.length');
  const heatingFrame = { ...frame, m: 'NORMAL', r: true, am: true, ol: false, fo: false, sv: 0, sa: 0 };
  let seq = 100;
  async function emit(changes) {
    await js(`mockSockets.at(-1).emit(${JSON.stringify({ ...heatingFrame, ...changes, seq: ++seq })})`);
  }
  const before = calls.length;
  await emit({ t: heatingFrame.t + 0.1 });
  assert.equal(await js('iconChanges.length'), 1, 'temperature alone leaves the icon link untouched');
  await click('#theme');
  await expectIcon('heatingLight');
  await click('#theme');
  await expectIcon('heating');
  for (const [state, changes] of [
    ['idle', { r: false }],
    ['disabled', { am: false }],
    ['idle', { r: false }],
    ['backup', { m: 'SENSOR BACKUP', tv: false }],
    ['safe', { m: 'SAFE MODE', tv: false }],
    ['safe', { fo: true }],
    ['safe', { ol: true }],
    ['idle', { r: false }],
    ['initialising', { m: 'BOOT', tv: false }],
    ['backup', { tv: false }],
    ['backup', { sv: 1 }],
    ['freeze', { m: 'FREEZE' }],
    ['heating', {}],
  ]) {
    await emit(changes);
    await expectIcon(state);
  }
  assert.deepEqual(calls.slice(before), [], 'favicon transitions do not make HTTP calls');
  assert.equal(await js('mockSockets.length'), socketCount, 'favicon transitions do not create sockets');
  await js('window.originalInOTA = transport.inOTA; window.originalConnection = connection; transport.inOTA = () => true; connection = "offline"; renderHome()');
  await expectIcon('safe');
  await click('#theme');
  await expectIcon('otaLight');
  await click('#theme');
  await js('transport.inOTA = window.originalInOTA; connection = window.originalConnection; renderHome()');
  await expectIcon('heating');

  await openPage('system', false);
  await emit({ r: false });
  await expectIcon('idle');
  const { targetId } = await cdp('Target.createTarget', { url: 'about:blank' });
  try {
    await cdp('Target.activateTarget', { targetId });
    await waitFor('document.hidden', 'background tab visibility');
    await emit({});
    await expectIcon('heating');
  } finally {
    await cdp('Target.closeTarget', { targetId });
    await cdp('Page.bringToFront');
  }
  await waitFor('!document.hidden', 'foreground tab visibility');
  await expectIcon('heating');

  await emit({ ol: true });
  await expectIcon('safe');
  setDown(true);
  await expectIcon('darkOffline', 420);
  setDown(false);
  await js('transport.sync().then(() => true)');
  await expectIcon('heating');

  await viewport(390, 844);
  await visit('/favicon-live');
  await expectIcon('heating');
  await cdp('Page.reload');
  await waitFor('document.readyState === "complete" && document.querySelector("#reading .unit")', 'reload');
  await expectIcon('heating');
  assert.deepEqual(iconRequests, [], 'Chromium selected inline SVG without requesting icon assets');

  await cdp('Emulation.setScriptExecutionDisabled', { value: true });
  await visit('/favicon-static');
  await expectIcon('boot');
  assert.equal(await js('typeof transport'), 'undefined');
  await visit('/favicon-fallback');
  assert.equal(await js('typeof transport'), 'undefined');
  await poll(() => iconRequests.includes('/favicon.ico'), 'browser loads ICO when SVG decoding fails');
  const fallbackHref = await js("document.querySelector('link[type=\"image/x-icon\"]').href");
  await cdp('Emulation.setScriptExecutionDisabled', { value: false });
  const staticTypes = await js(`Promise.all(['ico', 'svg'].map(async ext => {
    const response = await fetch('/favicon.' + ext);
    return [response.status, response.headers.get('content-type').split(';')[0], (await response.arrayBuffer()).byteLength];
  }))`);
  assert.deepEqual(staticTypes, [[200, 'image/x-icon', 4331], [200, 'image/svg+xml', svgBytes.length]]);

  await viewport(780, 520);
  await cdp('Page.navigate', { url: 'about:blank' });
  await waitFor("location.href === 'about:blank' && document.readyState === 'complete'");
  await js(`(() => {
    const icons = ${JSON.stringify([...icons])};
    const samples = sizes => icons.map(([state, url]) => '<div class="sample">' +
      sizes.map(size => '<img src="' + url + '" width="' + size + '" height="' + size + '">').join('') +
      '<span>' + state + '</span></div>').join('');
    document.body.innerHTML = '<style>' +
      'body{margin:24px;background:#e7ebf0;color:#19232e;font:14px system-ui,sans-serif}' +
      'h1{font-size:22px;margin:0 0 6px}p{margin:0 0 18px}' +
      'section{display:grid;grid-template-columns:repeat(7,1fr);padding:18px;border-radius:12px;margin-bottom:12px}' +
      '.light{background:#fafbfc}.dark{background:#252a32;color:#f0f2f4}' +
      '.sample{display:grid;align-items:center;justify-items:center;gap:6px}.sample span{font-size:12px;margin-top:6px}' +
      '</style><h1>Aura Orbit</h1><p>16 × 16, 32 × 32 и 48 × 48 px</p>' +
      '<section class="light">' + samples([16, 32, 48]) + '</section>' +
      '<section class="dark">' + samples([16, 32, 48]) + '</section>';
  })()`);
  await js("Promise.all([...document.images].map(img => img.decode())).then(() => true)");
  await shot('orbit-favicon');
  console.log('PASS favicon: state precedence, fresh/stale recovery, tab visibility, reload, theme, mobile viewport, SVG/ICO fallback and no extra HTTP or WS');
  return [['/favicon-live', icons.get('heating')], ['/favicon-static', icons.get('boot')], ['/favicon-fallback', fallbackHref]];
}
