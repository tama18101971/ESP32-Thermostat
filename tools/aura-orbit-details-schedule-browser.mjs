import assert from 'node:assert/strict';

const storage = 'aura.details.v1';
const stored = `JSON.parse(localStorage.getItem('${storage}'))`;
const id = key => `document.querySelector(${JSON.stringify('#' + key)})`;
const byKey = key => `[data-details-key="${key}"]`;
const tick = 'new Promise(resolve => setTimeout(resolve, 40))';

export async function checkDetailsSchedule({ js, cdp, click, waitFor, visit, viewport, shot, openPage, calls,
  enter, reopenTab, restartBrowser, confirmedSave, ds, ble, schedule, key, frame }) {
  const toggle = async (selector, open) => {
    await click(`${selector} > summary`);
    await waitFor(`document.querySelector(${JSON.stringify(selector)}).open === ${open}`);
    await js(tick);
  };
  const reload = async () => {
    const prior = await js('performance.timeOrigin');
    await cdp('Page.reload');
    await waitFor(`performance.timeOrigin !== ${prior} && document.readyState === 'complete' && fresh()`);
  };
  const openSystem = async () => {
    await openPage('system', true);
    await waitFor(`${id('mqttEdit')} && ${id('clockEdit')}`);
  };
  const openWifi = async () => {
    await openPage('wifi', true);
    await waitFor(`!!${id('wifiEdit')}`);
  };
  const openSensors = async () => {
    await openPage('sensors', true);
    await waitFor(`${id('sourceForm')} && ${id('wired_0')}`);
  };
  const refresh = () => js('refreshPage({force:true})');
  const emit = (seq, extra) => js(`mockSockets.at(-1).emit(${JSON.stringify({ ...frame, seq, ...extra })})`);
  const historyRequests = () => calls.filter(([method, route]) => method === 'GET' && route === '/api/graph').length;
  const recordWrites = () => js(`window.detailsWrites = 0; window.detailToggles = [];
    (() => { const set = Storage.prototype.setItem;
      Storage.prototype.setItem = function (k, value) {
        if (k === '${storage}') detailsWrites++;
        return set.call(this, k, value);
      };
      document.addEventListener('toggle', event => {
        if (event.target.matches('details')) detailToggles.push(event.isTrusted);
      }, true);
    })()`);

  await viewport(390, 844);
  await visit('/');
  await waitFor('fresh()');
  assert.deepEqual(await js(`[${id('regulationDetails')}.open, ${id('graphdetails')}.open, ${stored}]`), [false, true, null]);
  await waitFor('!!document.querySelector("#graphDetail svg")');
  assert.equal(historyRequests(), 1);
  await recordWrites();
  await toggle('#regulationDetails', true);
  await toggle('#graphdetails', false);
  await toggle('#graphdetails', true);
  await waitFor('!!document.querySelector("#graphDetail svg")');
  await waitFor('!!document.querySelector("#graphDetail svg")');
  assert.equal(historyRequests(), 2);
  assert.equal(await js('detailsWrites'), 3);
  await emit(2000, { t: 23.61 });
  await click('#theme');
  await openSystem();
  assert.deepEqual(await js(`[${id('deviceDetails')}.open, ${id('maintenanceDetails')}.open]`), [true, false]);
  await toggle('#deviceDetails', false);
  for (const [outer, inner] of [['mqttDetails', 'mqttEdit'], ['clockDetails', 'clockEdit']]) {
    await toggle('#' + outer, true);
    await toggle('#' + inner, true);
    await toggle('#' + outer, false);
    assert.equal(await js(`${id(inner)}.open`), true);
  }
  await toggle('#authDetails', true);
  await toggle('#maintenanceDetails', true);
  await toggle('#maintenanceDetails', false);
  assert.equal(await js('pageDirty'), false);
  let writes = await js('detailsWrites');
  await refresh();
  await emit(2001, { ol: true });
  assert.equal(await js(`${id('maintenanceDetails')}.open`), true);
  await click('#maintenanceDetails > summary');
  await waitFor(`${id('maintenanceDetails')}.open`);
  await emit(2002, { ol: false });
  assert.equal(await js(`${id('maintenanceDetails')}.open`), false);
  assert.equal(await js(`${stored}.system.maintenanceDetails`), false);
  assert.equal(await js('detailsWrites'), writes);
  assert.ok(await js('detailToggles.every(Boolean)'), 'Chromium delivers trusted native toggles, including programmed ones');

  await openWifi();
  await toggle('#wifiDetails', true);
  assert.equal(await js(`${id('wifiEdit')}.open`), true);
  await enter('#wifiSSID', 'unsaved fixture Wi-Fi');
  await emit(2003, { ol: true });
  assert.equal(await js(`${id('wifiForm')}.closest('fieldset').disabled`), true);
  await openPage('home', true);
  await openSystem();
  assert.equal(await js(`${id('maintenanceDetails')}.open`), true);
  await emit(2004, { ol: false });
  assert.equal(await js(`${id('maintenanceDetails')}.open`), false);
  await openWifi();
  assert.equal(await js(`${id('wifiSSID')}.value`), 'unsaved fixture Wi-Fi');
  assert.equal(await js('pageDirty'), true);
  assert.doesNotMatch(await js(`localStorage.getItem('${storage}')`), /fixture Wi-Fi/);
  await click('#discardDraft');
  await click('#modal53 button[type=submit]');
  assert.equal(await js('pageDirty'), false);

  let before = historyRequests();
  await reload();
  await waitFor('!!document.querySelector("#graphDetail svg")');
  await js(tick);
  assert.equal(historyRequests() - before, 1, 'reload should request recorded history once');
  assert.deepEqual(await js(`[${id('regulationDetails')}.open, ${id('graphdetails')}.open, document.body.classList.contains('light')]`), [true, true, true]);
  await openSystem();
  assert.deepEqual(await js(`[${id('deviceDetails')}.open, ${id('mqttDetails')}.open, ${id('mqttEdit')}.open,
    ${id('clockDetails')}.open, ${id('clockEdit')}.open, ${id('authDetails')}.open]`), [false, false, true, false, true, true]);
  before = historyRequests();
  await reopenTab();
  await viewport(390, 844);
  await waitFor('!!document.querySelector("#graphDetail svg") && fresh()');
  await js(tick);
  assert.equal(historyRequests() - before, 1, 'reopened tab should request recorded history once');
  before = historyRequests();
  await restartBrowser();
  await viewport(390, 844);
  await waitFor('!!document.querySelector("#graphDetail svg") && fresh()');
  assert.equal(historyRequests() - before, 1, 'restarted browser should request recorded history once');
  assert.equal(await js(`${id('regulationDetails')}.open`), true);
  await toggle('#graphdetails', false);
  await toggle('#regulationDetails', false);
  before = historyRequests();
  await reload();
  assert.equal(historyRequests(), before);
  assert.deepEqual(await js(`[${id('regulationDetails')}.open, ${id('graphdetails')}.open, ${stored}.home]`),
    [false, false, { regulationDetails: false, graphdetails: false }]);
  await toggle('#regulationDetails', true);
  await emit(2000, {});
  await emit(1, { bt: 1 });
  await waitFor(`liveStatus().system.uptimeSeconds === 1 && fresh()`);
  assert.deepEqual(await js(`[${id('regulationDetails')}.open, ${id('graphdetails')}.open, ${stored}.home]`),
    [true, false, { regulationDetails: true, graphdetails: false }]);

  const wired = ds.sensors.map((s, i) => ({ ...s, rom: `28-FF3C4A19030${i + 1}` }));
  const devices = ble.devices.slice(0, 3).map((s, i) => ({ ...s, mac: `02:AB:00:00:00:0${i + 1}`, act: i === 2 }));
  ds.sensors = wired;
  ble.devices = devices;
  const first = byKey('ble:02:ab:00:00:00:01'), second = byKey('ble:02:ab:00:00:00:02');
  const active = byKey('ble:02:ab:00:00:00:03'), wiredFirst = byKey('ds18b20:28-ff3c4a190301');
  await openSensors();
  await waitFor(`document.querySelector(${JSON.stringify(active)})?.open`);
  assert.deepEqual(await js(`[getComputedStyle($('busDiagnostics')).borderBottomWidth,
    getComputedStyle($('busDiagnostics').nextElementSibling).borderTopWidth]`), ['1px', '0px']);
  await toggle(first, true);
  await toggle(second, true);
  await toggle(active, false);
  await click('[data-sensor-filter=ds]');
  await toggle(wiredFirst, true);
  await toggle('#busDiagnostics', true);
  await click('[data-sensor-filter=ble]');
  assert.equal(await js("getComputedStyle($('sourceForm').closest('.section5')).borderTopWidth"), '1px');
  const open = selector => js(`document.querySelector(${JSON.stringify(selector)})?.open`);
  assert.deepEqual(await Promise.all([open(first), open(second), open(active), open('#busDiagnostics')]), [true, true, false, undefined]);
  await click('[data-sensor-filter=all]');
  assert.deepEqual(await Promise.all([open(wiredFirst), open('#busDiagnostics')]), [true, true]);
  await recordWrites();
  ds.sensors = [wired[1], wired[0]];
  ble.devices = [{ ...devices[2], mac: devices[2].mac.toLowerCase() }, devices[1]];
  await refresh();
  assert.equal(await js(`${id('wired_0')}.open`), false);
  assert.equal(await js(`${id('wired_1')}.open`), true);
  assert.equal(await open(active), false);
  assert.equal(await open(first), undefined);
  const newDevice = { ...devices[0], mac: '02:ab:00:00:00:04', act: true };
  ble.devices = [newDevice, ...devices];
  await refresh();
  assert.equal(await open(first), true);
  assert.equal(await open(byKey('ble:' + newDevice.mac)), true);
  assert.equal(await open(active), false);
  ds.sensors = [{ ...wired[0], rom: '' }, { ...wired[0], rom: 'invalid' }];
  await refresh();
  await toggle('#wired_0', true);
  ds.sensors = [wired[0], { ...wired[1], rom: wired[0].rom.toLowerCase() }];
  await refresh();
  assert.deepEqual(await js(`[${id('wired_0')}.dataset.detailsKey, ${id('wired_1')}.dataset.detailsKey,
    ${id('wired_0')}.open, ${id('wired_1')}.open]`), ['', '', false, false]);
  ds.sensors = wired;
  await refresh();
  assert.equal(await open(wiredFirst), true);
  assert.equal(await js('detailsWrites'), 0);
  await reload();
  await openSensors();
  await waitFor(`document.querySelector(${JSON.stringify(wiredFirst)})?.open && ${id('busDiagnostics')}.open`);
  assert.equal(await open(active), false);
  assert.equal(await open(first), true);

  const dirty = { home: { regulationDetails: true, graphdetails: 'true', stale: false },
    system: ['maintenanceDetails'], sensors: Object.fromEntries([['busDiagnostics', true],
      ...Array.from({ length: 131 }, (_, i) => [`ds18b20:28-${(i + 1).toString(16).padStart(12, '0')}`, true])]),
    stale: { maintenanceDetails: true } };
  await js(`localStorage.setItem('${storage}', ${JSON.stringify(JSON.stringify(dirty))})`);
  await reload();
  assert.deepEqual(await js(`[${id('regulationDetails')}.open, ${id('graphdetails')}.open]`), [true, true]);
  await toggle('#regulationDetails', false);
  const cleaned = await js(stored);
  assert.deepEqual(cleaned.home, { regulationDetails: false });
  assert.deepEqual(cleaned.system, {});
  assert.deepEqual(Object.keys(cleaned), ['climate', 'home', 'wifi', 'system', 'sensors']);
  assert.equal(Object.keys(cleaned.sensors).length, 129);
  assert.equal(cleaned.sensors['ds18b20:28-000000000001'], undefined);
  assert.equal(cleaned.sensors.busDiagnostics, true);
  for (const malformed of ['{broken', 'true', '[]']) {
    await js(`localStorage.setItem('${storage}', ${JSON.stringify(malformed)})`);
    await reload();
    assert.deepEqual(await js(`[${id('regulationDetails')}.open, ${id('graphdetails')}.open]`), [false, true]);
  }
  const { identifier } = await cdp('Page.addScriptToEvaluateOnNewDocument', { source: `
    const originalGet = Storage.prototype.getItem, originalSet = Storage.prototype.setItem;
    Storage.prototype.getItem = function(k) {
      if (k === '${storage}') throw new DOMException('read blocked', 'SecurityError');
      return originalGet.call(this, k);
    };
    Storage.prototype.setItem = function(k, value) {
      if (k === '${storage}') throw new DOMException('quota', 'QuotaExceededError');
      return originalSet.call(this, k, value);
    };` });
  await reload();
  await openWifi();
  await toggle('#wifiDetails', true);
  await openPage('home', true);
  await openWifi();
  assert.equal(await open('#wifiDetails'), true);
  await cdp('Page.removeScriptToEvaluateOnNewDocument', { identifier });
  await reload();
  console.log('PASS defaults, explicit false, redraw, reload, reopened tab, browser and mock device restart, theme, nested sections, OTA, drafts, sensors, bounded storage, storage errors and graph request deduplication');

  for (const open of [true, false]) {
    await openPage('climate', true);
    await waitFor('!!document.querySelector("#climateAdvanced")');
    await toggle('#climateAdvanced', open);
    await reload();
    await openPage('climate', true);
    await waitFor('!!document.querySelector("#climateAdvanced")');
    assert.equal(await js('$("climateAdvanced").open'), open);
    await openPage('home', true);
  }
  await openPage('history', true);
  await waitFor("!!document.querySelector('#page5 .section5:nth-of-type(3) .bar5 i')");
  assert.equal(await js("getComputedStyle(document.querySelector('#page5 .section5:nth-of-type(3) .bar5 i')).backgroundColor"), 'rgb(191, 115, 63)');
  assert.match(await js("document.querySelector('.phases').innerText"), /00:57:24/);
  await testSchedule({ js, cdp, click, waitFor, viewport, shot, openPage, calls, enter, confirmedSave, schedule, key });
}

async function testSchedule({ js, cdp, click, waitFor, viewport, shot, openPage, calls, enter, confirmedSave, schedule, key }) {
  const selector = '.schedule-delete5';
  const button = n => `#pointRows > :nth-child(${n}) ${selector}`;
  const points = () => js(`[...document.querySelectorAll('#pointRows > div')].map(row => row.firstElementChild.value)`);
  const scheduleWrites = () => calls.filter(([method, route]) => method === 'PUT' && route === '/api/schedule').length;
  const center = target => js(`(() => {
    const button = document.querySelector(${JSON.stringify(target)});
    button.scrollIntoView({block:'center'});
    const {x, y, width, height} = button.getBoundingClientRect();
    return {x:x + width / 2, y:y + height / 2};
  })()`);
  const startTheme = await js('document.body.classList.contains("light")');
  await openPage('schedule', true);
  await waitFor(`!!document.querySelector('${selector}')`);
  assert.deepEqual(await js("[...$('scheduleOn').options].map(option => option.textContent)"), ['Включено', 'Отключено']);
  assert.equal(await js("$('scheduleOn').value"), String(schedule.enabled));
  assert.equal(await js(`document.querySelector('${selector}').matches(':disabled')`), true);
  let location = await center(button(1));
  const color = () => js(`getComputedStyle(document.querySelector('${selector}')).color`);
  const disabledColor = await color();
  await cdp('Input.dispatchMouseEvent', { type: 'mouseMoved', ...location });
  assert.equal(await color(), disabledColor);
  await js(`transport.setToken(${JSON.stringify(key)})`);
  await waitFor(`document.querySelector('${selector}').matches(':enabled')`);
  const originalPoints = await points();
  const max = schedule.limits.maxPoints;
  for (let i = originalPoints.length; i < max; i++) await click('#addPoint');
  assert.equal(await js(`${id('addPoint')}.disabled`), true);
  assert.equal(await js(`${id('pointCount')}.textContent`), `${max} / ${max}`);
  assert.equal((await points()).length, max);

  async function geometry() {
    return js(`(() => {
      const rect = element => element.getBoundingClientRect();
      const rows = [...document.querySelectorAll('#pointRows > div')].map(row => {
        const [time, temp, button] = [...row.children].map(rect), svg = rect(row.querySelector('svg')), box = rect(row);
        return { width: button.width, height: button.height, icon: [svg.width, svg.height],
          dx: svg.x + svg.width/2 - (button.x + button.width/2),
          dy: svg.y + svg.height/2 - (button.y + button.height/2),
          fit: time.right <= temp.left && temp.right <= button.left && button.right <= box.right + .1 };
      });
      return { rows, noOverflow: document.documentElement.scrollWidth <= innerWidth };
    })()`);
  }
  const checkGeometry = async label => {
    const { rows, noOverflow } = await geometry();
    assert.ok(noOverflow && rows.length, label);
    for (const row of rows) assert.deepEqual(row, { width: 44, height: 44, icon: [18, 18], dx: 0, dy: 0, fit: true }, label);
  };

  const widths = [320, 360, 375, 390, 430, 768, 1024, 1440];
  for (const light of [startTheme, !startTheme]) {
    if (light !== startTheme) await click('#theme');
    for (const width of widths) {
      const heights = [Math.max(844, width + 100), Math.min(900, width - 70)];
      for (const height of heights) {
        await viewport(width, height);
        await checkGeometry(`${light ? 'light' : 'dark'} ${width}×${height}`);
      }
    }
  }
  await viewport(768, 900);
  await cdp('Input.dispatchMouseEvent', {type: 'mouseMoved', x: 1, y: 1});
  location = await center(button(1));
  const normal = await color();
  await cdp('Input.dispatchMouseEvent', {type: 'mouseMoved', ...location});
  await waitFor(`getComputedStyle(document.querySelector('${selector}')).color !== '${normal}'`);
  const hover = await js(`getComputedStyle(document.querySelector('${selector}')).backgroundColor`);
  await cdp('Input.dispatchMouseEvent', {type: 'mousePressed', button: 'left', clickCount: 1, ...location});
  assert.notEqual(await js(`getComputedStyle(document.querySelector('${selector}')).backgroundColor`), hover);
  await checkGeometry('active');
  await cdp('Input.dispatchMouseEvent', {type: 'mouseMoved', x: 1, y: 1, buttons: 1});
  await cdp('Input.dispatchMouseEvent', {type: 'mouseReleased', button: 'left', clickCount: 1, x: 1, y: 1});

  const keyboard = (key, code, windowsVirtualKeyCode) => cdp('Input.dispatchKeyEvent', {type: 'keyDown', key, code, windowsVirtualKeyCode})
    .then(() => cdp('Input.dispatchKeyEvent', {type: 'keyUp', key, code, windowsVirtualKeyCode}));
  await js('document.querySelector("#pointRows > :first-child input[type=number]").focus()');
  await keyboard('Tab', 'Tab', 9);
  assert.equal(await js(`document.activeElement.matches('${button(1)}:focus-visible') &&
    getComputedStyle(document.activeElement).outlineWidth === '2px'`), true);
  const beforeFirst = await points();
  const chart = await js(`${id('scheduleChart')}.innerHTML`);
  await keyboard(' ', 'Space', 32);
  assert.deepEqual(await points(), beforeFirst.slice(1));
  assert.notEqual(await js(`${id('scheduleChart')}.innerHTML`), chart);
  assert.equal(await js(`document.activeElement === ${id('pointRows')}.firstElementChild.firstElementChild`), true);
  const beforeMiddle = await points();
  await viewport(390, 844);
  await cdp('Emulation.setTouchEmulationEnabled', {enabled:true, maxTouchPoints:1});
  location = await center(button(3));
  await cdp('Input.dispatchTouchEvent', {type:'touchStart', touchPoints:[location]});
  await cdp('Input.dispatchTouchEvent', {type:'touchEnd', touchPoints:[]});
  await waitFor(`${id('pointRows')}.children.length === ${max - 2}`);
  assert.deepEqual(await points(), beforeMiddle.filter((_, i) => i !== 2));
  await cdp('Emulation.setTouchEmulationEnabled', {enabled:false});
  const beforeLast = await points();
  await click(button(beforeLast.length));
  assert.deepEqual(await points(), beforeLast.slice(0, -1));
  assert.equal(await js(`document.activeElement === ${id('addPoint')}`), true);
  await checkGeometry('after removal');
  while ((await points()).length > 1) await click(button(2));
  await checkGeometry('one remaining point');
  assert.equal(await js(`document.querySelector('${selector}').getAttribute('aria-label')`), 'Удалить точку 1');
  await click(button(1));
  assert.equal((await points()).length, 0);
  await click('#addPoint');
  assert.equal((await points()).length, 1);
  assert.equal(scheduleWrites(), 0);
  await click('#discardDraft');
  await click('#modal53 button[type=submit]');
  assert.deepEqual(await points(), originalPoints);
  await click(button(2));
  const edited = await points();
  assert.equal(await js(`!!${id('scheduleForm')}.dataset.edited`), true);
  await openPage('home', true);
  await openPage('schedule', true);
  assert.deepEqual(await points(), edited);
  assert.equal(scheduleWrites(), 0);
  await enter('#scheduleOn', 'false');
  await click('#scheduleForm button[type=submit]');
  await confirmedSave();
  assert.equal(scheduleWrites(), 1);
  assert.equal(schedule.enabled, false);
  assert.equal(schedule.points.length, originalPoints.length - 1);
  assert.equal(schedule.points.some(p => p.minute === 420), false);
  await cdp('Emulation.setEmulatedMedia', {features:[{name:'prefers-reduced-motion', value:'reduce'}]});
  for (const theme of ['dark', 'light']) {
    if ((theme === 'light') !== await js('document.body.classList.contains("light")')) await click('#theme');
    await js('window.scrollTo(0, 0)');
    await shot('schedule-delete-' + theme + '-390', '#pointRows');
  }
  console.log('PASS schedule geometry at 32 theme/width/orientation combinations, SVG centers (0, 0), hover, active, focus, disabled, keyboard, emulated touch, draft and save');
}
