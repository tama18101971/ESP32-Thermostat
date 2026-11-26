'use strict';

let sensorFilter = 'all';
const isMac = value => typeof value === 'string' && /^(?:[0-9a-f]{2}:){5}[0-9a-f]{2}$/i.test(value);
const utf8 = value => new TextEncoder().encode(value).length;
const sensorName = (item, index) => item.name || 'BLE · ' + (index + 1);
const bleState = state => ({ live: 'На связи', stale: 'Устарели', new: 'Новый', restoring: 'Восстановление' })[state] || state;
const sourceKind = kind => ({ ble: 'BLE', ds18b20: 'DS18B20', none: 'Нет доступного источника' })[kind] || 'Неизвестный источник';
const sourceReason = reason => ({
  none: 'Источник ещё не выбран',
  ds18b20_preferred: 'Используется предпочтительный датчик DS18B20',
  ble_live: 'Используется выбранный датчик BLE',
  ble_fallback: 'BLE-датчик недоступен; используется DS18B20',
  ble_restoring: 'Ожидается восстановление показаний BLE-датчика',
  no_source: 'Нет доступных показаний датчиков',
})[reason] || 'Причина выбора неизвестна';

function sensorDetailsKeys(items, keyFor) {
  const keys = items.map(keyFor);
  const duplicates = new Set(keys.filter((key, i) => keys.indexOf(key) !== i));
  return keys.map(key => detailsKeys.sensors.test(key) && !duplicates.has(key) ? key : '');
}

function sensorsView() {
  const dsRoute = '/api/sensors', bleRoute = '/api/ble';
  const ds = required(dsRoute), ble = required(bleRoute);
  const heading = title('06', 'Датчики', 'Показания, источники и диагностика датчиков.');
  if (!ds || !Array.isArray(ds.sensors)) return { html: heading + loadMessage(dsRoute) };
  const wireless = ble?.supported === true && Array.isArray(ble.devices);
  const devices = wireless ? ble.devices.filter(item => isMac(item.mac)) : [];
  // The API's ROM format contains the family and serial bytes, without the CRC byte.
  const wiredKeys = sensorDetailsKeys(ds.sensors, s => typeof s.rom === 'string' ? 'ds18b20:' + s.rom.toLowerCase() : '');
  const bleKeys = sensorDetailsKeys(devices, s => 'ble:' + s.mac.toLowerCase());
  const tabs = wireless ? `<div class="actions5">${[['all', 'Все'], ['ble', 'BLE'], ['ds', 'DS18B20']].map(([key, name]) =>
    `<button class="btn5" data-sensor-filter="${key}" aria-pressed="${key === sensorFilter}">${name}</button>`).join('')}</div>` : '';
  const wiredRows = ds.sensors.map((s, i) => `<details id="wired_${i}" data-details-key="${wiredKeys[i]}"><summary><div class="sensor5" style="flex:1">
    <div>DS18B20 · ${i + 1}<small class="muted5" id="wiredState_${i}" style="display:block">${dsLabel(s)}</small></div>
    <div class="value5" id="wiredTemp_${i}">${s.valid && s.online ? deg(s.raw) : '—'}</div></div></summary>
    ${row('Адрес ROM', s.rom || '—')}${row('Медиана', s.valid ? deg(s.median) : '—')}${row('Фильтрованная', s.valid ? deg(s.filtered) : '—')}
    ${row('Разрешение', unit(s.resolution, 'бит'))}${row('Ошибки чтения', s.failures)}${row('Место в реестре', s.slot === -1 ? 'Свободно' : s.slot)}
    ${row('Отсутствовал при поиске', s.absentScans)}${row('Состояние', typeof s.state === 'boolean' ? binary(s.state) : s.state)}</details>`).join('');
  const bleRows = devices.map((s, i) => `<details id="ble_${escapeHTML(s.mac)}" data-details-key="${bleKeys[i]}" ${s.act ? 'open' : ''}>
    <summary><div class="sensor5" style="flex:1"><div>${escapeHTML(sensorName(s, i))}
    <small class="muted5" style="display:block">${s.act ? 'Активный источник · ' : ''}${escapeHTML(bleState(s.state))}</small></div>
    <div class="value5" data-ble-reading="${s.hasValue && s.state === 'live' ? deg(s.t / 100) : '—'}">
      ${s.hasValue && s.state === 'live' ? deg(s.t / 100) : '—'}</div></div></summary>
    ${row('MAC', s.mac)}${row('Формат', s.fmt)}
    ${row('Влажность', s.hasValue && s.h >= 0 ? fmt(s.h / 100) + ' %' : '—')}
    ${row('Батарея', s.b >= 0 ? unit(s.b, '%') : '—')}${row('Напряжение', s.mv >= 0 ? unit(s.mv, 'мВ') : '—')}
    ${row('RSSI', unit(s.rssi, 'dBm'))}${row('Возраст данных', unit(s.ageS, 'с'))}${row('Предпочтительный источник', binary(s.pref))}
    <div class="sensorconfig5 config5"><fieldset data-write disabled><form data-sensor-name="${i}">
    <label class="line5"><span>Имя датчика</span><input type="text" value="${escapeHTML(s.name || '')}" maxlength="24" required autocomplete="off"></label>
    ${saveButton('Сохранить имя')}</form></fieldset></div></details>`).join('');
  const preference = wireless ? `<section class="section5 config5"><h2>Источник регулирования</h2>
    ${row('Активный', sourceKind(ble.active?.kind))}${row('Причина выбора', sourceReason(ble.active?.reason))}${row('Пропущенные объявления BLE', ble.dropped)}
    <fieldset data-write disabled><form id="sourceForm"><label class="line5"><span>Предпочтительный</span>
    <select id="sourceChoice"><option value="ds18b20" ${ble.preferred?.kind !== 'ble' ? 'selected' : ''}>DS18B20</option>
    ${ble.preferred?.kind === 'ble' && isMac(ble.preferred.mac) && !devices.some(s => s.mac === ble.preferred.mac)
      ? `<option value="${escapeHTML(ble.preferred.mac)}" selected disabled>${escapeHTML(ble.preferred.mac)} · недоступен</option>` : ''}
    ${devices.map((s, i) => `<option value="${escapeHTML(s.mac)}" ${s.mac === ble.preferred?.mac ? 'selected' : ''}>${escapeHTML(sensorName(s, i))}</option>`).join('')}
    </select></label>${saveButton('Применить')}</form></fieldset>
    <p class="note5">Термостат выбирает активный источник по доступности измерений.</p></section>` : '';
  return {
    html: heading + tabs + (wireless && sensorFilter !== 'ds' ? `<h2>Bluetooth LE · ${devices.length}</h2>${bleRows ||
      '<p class="empty5">Датчики BLE пока не обнаружены.</p>'}` : '') +
      (!wireless || sensorFilter !== 'ble' ? `<h2>Проводные датчики · ${escapeHTML(ds.count)}</h2>${wiredRows}` : '') +
      (!ble ? loadMessage(bleRoute) : '') + (sensorFilter !== 'ble' ? `<details id="busDiagnostics"><summary>Диагностика шины</summary>
      ${row('DS18B20 на связи', ds.onlineCount + ' / ' + ds.count)}${row('Известные слоты', ds.knownSlots)}
      ${row('CRC', ds.crcErrors)}${row('Потери', ds.lossEvents)}${row('Ошибки чтения', ds.readGlitches)}
      ${row('Перепривязки', ds.rebinds)}${row('Удаления из реестра', ds.registryEvictions)}
      ${row('Перезапуски датчика', ds.powerOnResets)}${row('Проверка застывания', binary(ds.stuckVerifying))}
      ${row('Восстановление', binary(ds.recovering))}${row('Измерения для восстановления', ds.recoverySamples)}</details>` : '') + preference,
    bind() {
      $('page5').querySelectorAll('[data-sensor-filter]').forEach(button => button.onclick = () => {
        if (pageDirty || commandBusy) return setNotice('Сохраните изменения или отмените их перед сменой фильтра.');
        sensorFilter = button.dataset.sensorFilter;
        renderPage(true);
        $('page5').querySelector('[aria-pressed=true]')?.focus();
      });
      if ($('sourceForm')) $('sourceForm').onsubmit = event => {
        event.preventDefault();
        const value = $('sourceChoice').value;
        if (value !== 'ds18b20' && !devices.some(item => item.mac === value)) return setNotice('Выберите доступный датчик.');
        void save('/api/ble/source', value === 'ds18b20' ? { source: value } : { source: 'ble', mac: value }, { form: event.currentTarget });
      };
      $('page5').querySelectorAll('[data-sensor-name]').forEach(form => form.onsubmit = event => {
        event.preventDefault();
        const name = form.querySelector('input').value.trim();
        if (!name || utf8(name) > 24 || /[\x00-\x1f\x7f]/.test(name)) return setNotice('Имя должно занимать от 1 до 24 байт UTF‑8.');
        void save('/api/ble/name', { name, mac: devices[Number(form.dataset.sensorName)].mac }, { form });
      });
    },
  };
}

function dsLabel(sensor) {
  return sensor.online ? sensor.valid ? 'Достоверные данные' : 'Недостоверные данные' : 'Нет связи';
}

function updateWired(frame, freshData) {
  $('page5').querySelectorAll('[data-ble-reading]').forEach(element => {
    const text = freshData ? element.dataset.bleReading : '—';
    if (element.textContent !== text) element.textContent = text;
  });
  for (const i of [0, 1]) {
    if (!freshData) {
      setText('wiredTemp_' + i, '—');
      setText('wiredState_' + i, 'Нет свежих данных');
    } else if (frame && typeof frame['s' + i + 'o'] === 'boolean') {
      const online = frame['s' + i + 'o'], valid = frame['s' + i];
      setText('wiredTemp_' + i, online && valid ? deg(frame['s' + i + 't']) : '—');
      setText('wiredState_' + i, dsLabel({ online, valid }));
    }
  }
}
