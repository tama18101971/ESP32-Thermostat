'use strict';

let scanResult, otaFormat, otaChip, otaAttempted = false;
let recoveryAvailable;

const input = (id, label, value, type = 'text', attrs = '') =>
  `<label class="line5"><span>${label}</span><input id="${id}" type="${type}" value="${escapeHTML(value ?? '')}" ${attrs}></label>`;
const systemAction = (id, label, detail, caption, gate = '') =>
  `<div class="system-action5"><span>${label}<small>${detail}</small></span>
    <button type="button" id="${id}" class="btn5" ${gate ? 'data-maintenance="' + gate + '"' : ''}>${caption}</button></div>`;

function updateAuth() {
  setText('authState', transport.hasToken() ? 'Ключ введён' : 'Только чтение');
  setText('authButton', transport.hasToken() ? 'Удалить ключ' : 'Ввести ключ');
}

function shortDevice(device) {
  const board = String(device || '').match(/\(([^)]+)\)/)?.[1];
  const chip = (board || '').match(/^esp32(?:-[a-z]\d+)?\b/i) || String(device || '').match(/\besp32(?:-[a-z]\d+)?\b/i);
  return chip ? chip[0].toUpperCase() : device || '—';
}

function wifiView(w) {
  const status = wifiProgress || (w.testing ? 'Подключаемся…' : w.wifiError ? wifiFailure(w) : '');
  return `<p id="wifiStatus" role="status">${escapeHTML(status)}</p>
    ${wifiOptions(w)}
    <details id="wifiDetails"><summary>Параметры подключения</summary>${row('Подключение', ({ CONNECTED: 'Подключено', CONNECTING: 'Подключается', IDLE: 'Нет подключения' })[w.state] || w.state)}
    ${row('SSID', w.ssid || '—')}${row('IP', w.ip || '—')}${row('MAC', w.mac || '—')}${row('mDNS', w.mdnsUrl || w.mdns)}
    ${row('RSSI', w.connected ? unit(w.rssi, 'dBm') : '—')}${row('Канал', w.staChannel)}
    ${row('Ошибки подключения', w.fails)}${row('Интервал переподключения', unit(w.backoffSec, 'с'))}
    ${row('Точка доступа', w.apActive ? 'Активна' : 'Выключена')}
    ${w.apActive ? row('SSID точки доступа', w.apSsid) + row('Адрес точки доступа', w.apIp) + row('Клиенты', w.apClients) : ''}
    </details>`;
}

function wifiOptions(w) {
  return `<details id="wifiEdit" open><summary>Доступные сети · 2,4 ГГц</summary>
    <fieldset data-write disabled>
      <div class="actions5"><button type="button" class="btn5 primary" id="scanBtn">Найти сети</button>
      <button type="button" class="btn5" id="otherWifi">Скрытая сеть</button></div>
      <div id="scanResults" aria-live="polite"></div>
      <p class="note5">Во время поиска ${w.apActive ? 'связь через точку доступа может прерваться' : 'возможна короткая пауза связи'}${esp8266UI ? '' : ', поиск датчиков BLE приостановится'}.</p>
    </fieldset></details>
    <details><summary>Дополнительно</summary><div class="config5">
    <fieldset data-write disabled><form id="wifiForm">
    ${input('wifiHost', 'Имя mDNS', w.mdns, 'text', 'required maxlength="32" autocomplete="off"')}
    <div class="actions5"><button type="submit" class="btn5">Сохранить имя</button>
    <button type="button" id="editNetwork" class="btn5">Изменить сеть вручную</button></div>
    </form></fieldset></div></details>`;
}

function mqttView(m) {
  return `${row('Соединение', m.connected ? 'Подключено' : ({ connecting: 'Подключается', disabled: 'Отключено' })[m.state] || m.state)}
    ${row('Публикации', m.published)}${row('Переподключения', m.reconnects)}${row('Потери', m.dropped)}
    ${row('Идентификатор устройства', m.deviceId)}
    <details class="config-inner5" id="mqttEdit"><summary>Настройки MQTT</summary><div class="config5">
    <fieldset data-write disabled><form id="mqttForm"><label class="line5"><span>MQTT</span><select id="mqttEnabled">
    <option value="true" ${m.enabled ? 'selected' : ''}>Включен</option><option value="false" ${m.enabled ? '' : 'selected'}>Отключен</option></select></label>
    ${input('mqttHost', 'Брокер', m.host, 'text', 'maxlength="63" autocomplete="off"')}
    ${input('mqttPort', 'Порт', m.port, 'number', 'min="1" max="65535" step="1" required')}
    ${input('mqttUser', 'Пользователь', m.user, 'text', 'maxlength="27" autocomplete="off"')}
    ${input('mqttPrefix', 'Префикс', m.prefix, 'text', 'maxlength="23" autocomplete="off"')}
    ${input('mqttPass', 'Новый пароль', '', 'password', 'maxlength="51" placeholder="Не менять" autocomplete="new-password"')}
    <label class="line5"><span>Показать новый пароль</span><input type="checkbox" id="mqttShow"></label>
    <label class="line5"><span>Очистить сохранённый пароль</span><input type="checkbox" id="mqttClear"></label>
    ${saveButton()}</form></fieldset><p class="note5">Пустой адрес брокера отключает MQTT.</p></div></details>`;
}

function accessSection() {
  return `<details id="authDetails"><summary>Доступ</summary><div class="line5"><span>Ключ доступа</span><strong id="authState"></strong></div>
      <div class="actions5"><button class="btn5" id="authButton"></button></div>
      <p class="note5">Браузер запоминает ключ для этого адреса. Используйте HTTP в доверенной локальной сети.</p></details>`;
}

const backToSystem = '<button class="back" data-page5="system">‹ Система</button>';

function wifiPage() {
  const w = required('/api/wifi');
  return {
    html: backToSystem + title('08', 'Настройка Wi-Fi', 'Подключение термостата к домашней сети.') +
      (w ? `<div class="split5">${stat(w.connected ? '✓ Подключено' : 'Сеть', escapeHTML(w.ssid || '—'))}
        ${stat(w.connected ? 'IP-адрес' : 'Подключение', w.connected ? escapeHTML(w.ip) : 'Нет связи с сетью')}</div>
        ${wifiView(w)}` : loadMessage('/api/wifi')) +
      systemAction('apBtn', 'Точка доступа', 'Временное подключение к термостату', 'Включить', 'write') + accessSection(),
    bind() {
      if (w) bindWifi(w);
      bindAccess();
      bindAP();
    },
  };
}

function otaPage() {
  if (!esp8266UI && (uiRelease || recoveryAvailable)) {
    return {
      html: backToSystem + title('09', 'Обновление по Wi-Fi', '') +
        `<div class="split5 ota-versions">${stat('Контроллер', '<span id="otaDevice"></span>')}
        ${stat('Прошивка', '<span id="otaFirmware"></span>')}${stat('Интерфейс', UI_VERSION)}</div>
        <nav class="ota-links" aria-label="Обновление и восстановление">
        ${/^2\.[0-5]\./.test(liveStatus().system?.firmware || '') ? '' :
          `<a class="ota-package" href="/recovery#update-all">${navIcon('M12 16V3m-5 5 5-5 5 5M4 14v6h16v-6')}
          <span>Обновить термостат<small>Один файл update.aura для прошивки и веб-интерфейса</small></span></a>`}
        <a href="/recovery#update-firmware">${navIcon('M5 5h14v14H5zM9 2v3m6-3v3M9 19v3m6-3v3M2 9h3m-3 6h3m14-6h3m-3 6h3M9 9h6v6H9z')}
          <span>Обновить прошивку<small>Выберите firmware.bin. При записи реле временно выключится.</small></span></a>
        <a href="/recovery#update-interface">${navIcon('M2 4h20v16H2zM2 9h20M10 9v11')}
          <span>Обновить интерфейс<small>Выберите thermostat-ui.bin. Проверьте новую версию перед переключением.</small></span></a>
        <a href="/recovery#emergency">${navIcon('M3 11a9 9 0 1 1 2 7M3 5v6h6M12 7v5l3 2')}
          <span>Восстановление<small>Вернитесь к сохранённой версии или восстановите повреждённое хранилище.</small></span></a>
        </nav><p class="note5">Для изменений понадобится ключ доступа. Его нужно ввести на встроенной странице.</p>`,
    };
  }
  return {
    html: backToSystem + title('09', 'Обновление по Wi-Fi', 'Установка прошивки или веб-интерфейса из файла .bin.') +
      `<div class="split5">${stat('Контроллер', '<span id="otaDevice"></span>')}
      ${stat('Прошивка', '<span id="otaFirmware"></span>')}${stat('Интерфейс', UI_VERSION)}</div>
      <p class="ota-warning">При входе в режим OTA термостат выключит реле. Подготовьте файл для своей платы заранее. Запись LittleFS заменит веб-интерфейс.</p>
      <section class="section5"><h2 id="otaState"></h2>
      ${systemAction('otaBtn', 'Режим OTA', 'Потребуется подтверждение', 'Войти в OTA', 'write')}
      ${systemAction('otaContinue', 'Файл обновления', 'Текущая сессия OTA', 'Выбрать')}
      ${systemAction('otaObserve', 'Проверка связи', 'Чтение статуса после OTA', 'Проверить')}
      ${systemAction('releaseBtn', 'Блокировка OTA', 'Вернуть управление реле термостату', 'Снять', 'release')}
      </section>
      ${accessSection()}`,
    bind() {
      bindAccess();
      bindOTA();
    },
  };
}

function clockRows(clock) {
  const rtc = clock.rtcPresent === true
    ? row('Останов RTC', binary(clock.rtcOscStopped)) + row('Дрейф RTC', clock.driftValid ? unit(clock.rtcDriftSeconds, 'с') : '—')
    : '';
  return row('Источник времени', clock.source) + row('RTC обнаружен', binary(clock.rtcPresent)) +
    row('Достоверность времени', binary(clock.valid)) + rtc + row('Синхронизации SNTP', clock.sntpSets) +
    row('Последняя синхронизация', at(clock.lastNtpSyncUtc, clock.utcOffsetMin));
}

function flashRows(sys) {
  const flash = sys.flash;
  const wear = flash?.wear;
  const uptime = sys.uptimeSeconds;
  const rate = Number.isFinite(sys.nvsErases) && uptime > 0
    ? fmt(sys.nvsErases * 86400 / uptime, 2) + (uptime < 86400 ? ' · менее суток наблюдения' : '')
    : '—';
  const state = sys.nvsHealthy === false ? 'Журнал недоступен' :
    flash?.retryMs > 0 ? 'Ошибка записи · повтор через ' + duration(Math.ceil(flash.retryMs / 1000)) :
    flash?.writeError ? 'Ошибка записи · повтор разрешён' : sys.nvsHealthy ? 'Готов' : 'Нет данных';
  const wearState = flash?.wearError ? 'Ошибка статистики' :
    !wear ? 'Нет данных' : flash.wearIncomplete ? 'Статистика неполная' : 'Учтено с начала наблюдения';
  return row('Журнал Flash', state) +
    row('Записи с переносами', sys.nvsWrites) + row('Стирания журнала', sys.nvsErases) +
    row('Ротации', sys.nvsRotations) + row('Пропуски дублей', flash?.duplicates) +
    row('Ошибки записи', flash?.writeErrors) + row('Отложенные попытки', flash?.deferred) +
    row('Потери настроек', sys.nvsDropped) + row('Средний темп стираний, в сутки', rate) +
    row('Максимальное время стирания', unit(sys.nvsEraseMsMax, 'мс')) +
    row('Статистика износа', wearState) + (wear ?
      row('Стирания с начала наблюдения', wear.total) + row('Максимум на сектор', wear.max) +
      row('Стирания области статистики', wear.statsErases) +
      wear.sectors.map((count, index) => row('Сектор ' + index, count)).join('') : '');
}

function systemView() {
  const s = liveStatus(), settings = required('/api/settings');
  const m = esp8266UI ? null : required('/api/mqtt');
  const clock = s.clock, sys = s.system;
  const diagnostics = `${row('Устройство', shortDevice(sys.device))}${row('Прошивка', sys.firmware)}${row('Web UI устройства', UI_VERSION)}
    <div class="line5" hidden><span>Температура процессора</span><strong id="chipTempLive"></strong></div>
    ${row('Сборка прошивки', sys.buildTime)}${row('Сокеты', sys.wsSlots === undefined ? '—' : sys.wsClients + ' / ' + sys.wsSlots)}
    ${row('Сохранения циклов', sys.cycleSaves)}${row('Настройки ожидают записи во flash', binary(settings?.dirty ?? sys.settingsDirty))}`;
  return {
    html: title('07', 'Система', 'Связь, время, память и обслуживание контроллера.') + `
      <div class="split5">${stat('Свободная RAM', '<span id="heapLive">' + fmt(sys.freeHeap / 1024, 1) + '</span> <small>KiB</small>', 'ram-extra5')}
      ${stat('Время работы', '<span id="uptimeLive">' + duration(sys.uptimeSeconds, true) + '</span>', 'uptime-extra5')}</div>
      <div class="system-pages">
        <button data-page5="wifi"><span>Настройка Wi-Fi<small>Сеть и точка доступа</small></span></button>
        <button data-page5="ota"><span>Обновление по Wi-Fi<small>Прошивка, веб-интерфейс и восстановление</small></span></button>
      </div>
      <details id="deviceDetails" open><summary>Устройство и диагностика</summary>${diagnostics}</details>
      <details id="clockDetails"><summary>Часы и время</summary>
      <div class="line5"><span>Локальное время</span><strong id="clockLive">${escapeHTML(clock.valid ? at(clock.epochUtc, clock.utcOffsetMin) : '—')}</strong></div>
      <div id="clockRows">${clockRows(clock)}</div>
      <details class="config-inner5" id="clockEdit"><summary>Настройка часового пояса</summary>
      ${settings ? `<fieldset data-write disabled><form id="clockForm">
      ${input('offset', 'Смещение UTC, минут', settings.utcOffsetMin, 'number', 'min="-720" max="840" step="1" required')}
      ${saveButton('Применить')}</form></fieldset>` : loadMessage('/api/settings')}
      <p class="note5">Фиксированное смещение UTC. Автоматический переход на летнее время не предусмотрен.</p></details></details>
      ${esp8266UI || m?.supported === false ? '' : `<details id="mqttDetails"><summary>MQTT</summary>${m ? mqttView(m) : loadMessage('/api/mqtt')}</details>`}
      <details id="flashDetails"><summary>Флеш-память</summary><div id="flashRows">${flashRows(sys)}</div></details>
      <details id="maintenanceDetails"><summary>Обслуживание</summary>
      ${systemAction('exportBtn', 'Экспорт', 'Настройки и статистика в JSON', 'Скачать')}
      ${systemAction('rebootBtn', 'Перезагрузка', 'Устройство временно потеряет связь', 'Перезапустить', 'write')}
      ${systemAction('factoryBtn', 'Заводской сброс', 'Настройки и журнал будут стёрты', 'Сбросить', 'write')}
      </details>
      ${accessSection()}`,
    bind() {
      if (m?.supported) bindMqtt(m);
      if ($('clockForm')) $('clockForm').onsubmit = event => {
        event.preventDefault();
        const offset = $('offset').valueAsNumber;
        if (!Number.isInteger(offset) || offset < -720 || offset > 840) return setNotice('Смещение должно быть целым числом от −720 до 840 минут.');
        void save('/api/settings', offset === settings.utcOffsetMin ? {} : { utcOffsetMin: offset }, { form: event.currentTarget });
      };
      bindAccess();
      bindMaintenance();
    },
  };
}

function updateSystemControls() {
  const active = transport.inOTA();
  if ($('exportBtn')) $('exportBtn').disabled = active || commandBusy;
  const sys = liveStatus().system;
  setText('otaDevice', esp8266UI ? 'ESP8266' : shortDevice(sys.device));
  setText('otaFirmware', sys.firmware || '—');
  if (!$('otaContinue')) return;
  setText('otaState', active ? 'Сессия OTA' : otaLocked() ? 'Реле заблокировано' :
    !fresh() ? 'Ожидание связи' : transport.hasToken() ? 'Подготовка' : 'Для обновления нужен ключ доступа');
  $('otaBtn').parentElement.hidden = otaLocked();
  $('releaseBtn').parentElement.hidden = !otaLocked();
  $('otaContinue').parentElement.hidden = !active || !otaFormat || otaAttempted;
  $('otaContinue').disabled = commandBusy || !transport.hasToken();
  $('otaObserve').parentElement.hidden = !active;
  $('otaObserve').disabled = commandBusy;
}

function byteLimit(value, max, label, jsonLiteral = false) {
  const encoded = jsonLiteral ? JSON.stringify(value).slice(1, -1) : value;
  if (utf8(encoded) > max || /[\x00-\x1f\x7f]/.test(value)) {
    throw new Error(label + ' · допустимо до ' + max + ' байт, без управляющих символов.');
  }
}

function wifiSignal(rssi) {
  const n = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -77 ? 2 : 1;
  return '<span class="wifiBars" aria-hidden="true">' + '▂▄▆█'.slice(0, n) +
    '<i>' + '▂▄▆█'.slice(n) + '</i></span><span>' +
    ['', 'Слабый', 'Средний', 'Хороший', 'Отличный'][n] + ' сигнал</span>';
}

const wifiDelay = ms => new Promise(resolve => setTimeout(resolve, ms));
let wifiProgress = '', wifiConnecting = false;

async function findNetworks() {
  if (scanResult?.scanning || !writeAllowed()) return;
  wifiProgress = '';
  setText('wifiStatus', '');
  const job = scanResult = { scanning: true };
  const deadline = Date.now() + 32000;
  showNetworks();
  try {
    let reply = await service('/api/wifi/scan');
    while (reply?.scanning || reply?.idle) {
      if (Date.now() >= deadline) throw new DeviceError('Поиск занял слишком много времени. Повторите поиск.');
      await wifiDelay(1100);
      if (scanResult !== job || page !== 'wifi' || transport.inOTA()) return;
      try {
        reply = await transport.scanStatus();
      } catch (error) {
        if (error.status && error.status !== 503) throw error;
      }
    }
    if (reply?.error || !Array.isArray(reply?.networks)) throw new DeviceError('Не удалось получить список сетей. Повторите поиск.');
    job.networks = reply.networks.filter(net => net.ssid).sort((a, b) => b.rssi - a.rssi);
  } catch (error) {
    job.error = errorText(error);
  } finally {
    job.scanning = false;
    showNetworks();
  }
}

function showNetworks() {
  const box = $('scanResults'), w = resources.get('/api/wifi');
  if (!box || !w) return;
  const busy = scanResult?.scanning;
  for (const id of ['scanBtn', 'otherWifi', 'editNetwork']) $(id).disabled = Boolean(busy || w.testing);
  $('scanBtn').textContent = busy ? 'Ищем сети…' : scanResult?.networks ? 'Обновить' : 'Найти сети';
  box.classList.toggle('searching', !!busy);
  box.textContent = busy ? 'Поиск может занять до 30 секунд' : scanResult?.error || '';
  if (!scanResult?.networks) return;
  if (!scanResult.networks.length) box.textContent = 'Сети не найдены. Проверьте диапазон 2,4 ГГц или введите имя сети вручную.';
  for (const net of scanResult.networks) {
    const current = w.connected && w.ssid === net.ssid && Boolean(w.hasPassword) === Boolean(net.secure);
    const item = document.createElement('button');
    item.type = 'button';
    item.className = 'line5 wifiNetwork';
    item.disabled = !!w.testing;
    item.innerHTML = `<span><b>${escapeHTML(net.ssid)}</b><small>${wifiSignal(net.rssi)} · ${net.secure ? 'Защищена' : 'Открыта'}</small></span>
      <strong>${current ? '✓ Подключено' : '›'}</strong>`;
    item.onclick = () => selectNetwork(w, net);
    box.append(item);
  }
}

function selectNetwork(w, net) {
  const manual = !net;
  const same = !manual && net.ssid === w.ssid && Boolean(net.secure) === Boolean(w.hasPassword);
  if (same && w.connected) {
    modal('Вы уже подключены', '<p>' + escapeHTML(net.ssid) + '</p>', 'Закрыть');
    return;
  }
  modal(manual ? 'Другая сеть' : net.ssid,
    (manual ? input('wifiSSID', 'Имя сети', '', 'text', 'required maxlength="32" data-initial-focus autocomplete="off"') +
      '<label class="line5">Открытая сеть<input id="wifiOpen" type="checkbox"></label>' : '') +
    `<div id="wifiSecret">${input('wifiPass', 'Пароль Wi-Fi', '', 'password',
      'maxlength="64" autocomplete="new-password" ' + (manual ? '' : 'data-initial-focus ') +
      (same ? 'placeholder="Оставить прежний"' : 'required'))}
      <label class="line5">Показать пароль<input type="checkbox" id="wifiShow"></label></div>
      <p id="wifiWarning">Сеть открыта. Данные могут быть доступны другим пользователям. Сохранённый пароль будет удалён при подключении.</p>
      <p>Связь с термостатом может прерваться. После смены сети подключитесь к ней и откройте ${escapeHTML(w.mdnsUrl || 'новый адрес из списка устройств роутера')}.</p>`,
    'Подключиться', () => {
      const ssid = manual ? $('wifiSSID').value : net.ssid;
      const password = $('wifiPass').disabled ? '' : $('wifiPass').value;
      byteLimit(ssid, 32, 'Имя сети');
      byteLimit(password, 64, 'Пароль');
      if (password && (utf8(password) < 8 || (utf8(password) === 64 && !/^[0-9a-f]{64}$/i.test(password))))
        throw new DeviceError('Пароль должен содержать 8–63 байта или 64 шестнадцатеричных знака.');
      const payload = { ssid };
      if (password || $('wifiPass').disabled) payload.password = password;
      if (Number.isInteger(net?.channel) && net.channel >= 1 && net.channel <= 13) payload.staChannel = net.channel;
      if (wifiConnecting || !writeAllowed()) throw new DeviceError('Нет связи или доступа. Повторите попытку.');
      void connectWifi(w, payload);
    });
  const pass = $('wifiPass');
  $('wifiShow').onchange = () => { pass.type = $('wifiShow').checked ? 'text' : 'password'; };
  function security() {
    const open = manual ? $('wifiOpen').checked : !net.secure;
    pass.disabled = $('wifiSecret').hidden = open;
    $('wifiWarning').hidden = !open;
    pass.value = '';
    if (open && !manual) $('modal53').querySelector('[data-cancel]').focus();
  }
  if (manual) $('wifiOpen').onchange = security;
  security();
}

async function connectWifi(w, payload) {
  const report = text => {
    wifiProgress = text;
    if (page === 'wifi') setText('wifiStatus', text);
  };
  const lost = 'Проверьте подключение к сети «' + payload.ssid + '». Откройте ' +
    (w.mdnsUrl || 'адрес термостата в списке устройств роутера') + ' или вернитесь к прежней сети.';
  wifiConnecting = true;
  updateControls();
  report('Подключаемся к «' + payload.ssid + '»… Если связь прервётся, откройте ' +
    (w.mdnsUrl || 'новый адрес из списка устройств роутера') + ' в выбранной сети.');
  const deadline = Date.now() + 60000;
  try {
    try {
      await transport.put('/api/settings', payload, { confirmed: true, acceptedOnly: true });
    } catch (error) {
      if (!error.uncertain) throw error;
    }
    while (Date.now() < deadline) {
      await wifiDelay(1500);
      if (transport.inOTA()) break;
      let next;
      try { next = await transport.get('/api/wifi'); } catch { continue; }
      if (next.testing || (w.attempt != null && next.attempt === w.attempt)) continue;
      if (next.wifiError || (next.connected && next.ssid === payload.ssid)) {
        resources.set('/api/wifi', next);
        report(next.wifiError ? wifiFailure(next) : 'Подключено к ' + next.ssid + ' · ' + next.ip);
        if (page === 'wifi') showNetworks();
        return;
      }
    }
    report('Связь не подтверждена. ' + lost);
  } catch (error) {
    report(errorText(error));
  } finally {
    wifiConnecting = false;
    updateControls();
    if (page === 'wifi' && !pageDirty && !commandBusy) renderPage(true);
  }
}

function wifiFailure(w) {
  return (w.wifiError === 'storage' ? 'Не удалось сохранить сеть.' : 'Подключение не удалось. Проверьте пароль и сигнал.') +
    (w.ssid ? ' Восстановлены параметры сети «' + w.ssid + '».' : ' Выберите сеть ещё раз.');
}

function bindWifi(w) {
  showNetworks();
  $('scanBtn').onclick = findNetworks;
  $('otherWifi').onclick = () => selectNetwork(resources.get('/api/wifi'));
  $('editNetwork').onclick = () => {
    const current = resources.get('/api/wifi');
    selectNetwork(current);
    $('wifiSSID').value = current.ssid;
  };
  $('wifiForm').onsubmit = event => {
    event.preventDefault();
    const hostname = $('wifiHost').value.trim();
    if (!/^[a-z0-9](?:[a-z0-9-]{0,30}[a-z0-9])?$/i.test(hostname))
      return setNotice('Имя mDNS — до 32 знаков, латиница, цифры и дефис.');
    const form = event.currentTarget;
    confirmAction('Имя mDNS', 'Термостат переподключится к сети.', 'Сохранить',
      () => save('/api/settings', hostname === w.mdns ? {} : { hostname }, { form }));
  };
}

function bindMqtt(m) {
  const form = $('mqttForm');
  $('mqttShow').onchange = () => { $('mqttPass').type = $('mqttShow').checked ? 'text' : 'password'; };
  form.onsubmit = event => {
    event.preventDefault();
    const values = {
      enabled: $('mqttEnabled').value === 'true', host: $('mqttHost').value.trim(), port: $('mqttPort').valueAsNumber,
      user: $('mqttUser').value, prefix: $('mqttPrefix').value || 'homeassistant', password: $('mqttPass').value,
    };
    try {
      if (!values.host && values.enabled && m.host === '') throw new Error('Укажите брокер для включения MQTT.');
      if (!values.host) values.enabled = false;
      for (const [key, max, label] of [['host', 63, 'Брокер'], ['user', 27, 'Имя'], ['prefix', 23, 'Префикс'], ['password', 51, 'Пароль']]) {
        byteLimit(values[key], max, label, true);
      }
      if (!Number.isInteger(values.port) || values.port < 1 || values.port > 65535) throw new Error('Укажите порт от 1 до 65535.');
      if ($('mqttClear').checked && values.password) throw new Error('Очистите поле нового пароля перед сбросом.');
    } catch (error) { return setNotice(error.message); }
    const payload = Object.fromEntries(Object.entries(values).filter(([key, value]) =>
      key === 'password' ? value.length > 0 : value !== m[key]));
    if ($('mqttClear').checked) payload.password = '';
    if ($('mqttClear').checked) {
      confirmAction('Очистка пароля MQTT', 'Сохранённый пароль брокера будет удалён.', 'Очистить', async () => {
        await save('/api/mqtt', payload, { form });
      });
    } else {
      void save('/api/mqtt', payload, { form });
    }
  };
}

function modal(titleText, body, label, accept) {
  const dialog = $('modal53');
  const wasOpen = dialog.open;
  const opener = wasOpen ? dialog.restoreFocus : document.activeElement;
  const card = document.createElement('form');
  dialog.restoreFocus = opener;
  card.innerHTML = `<h2 id="modalTitle53">${escapeHTML(titleText)}</h2>${body}
    <p class="error5" role="status"></p><div class="actions5">
    ${accept ? '<button type="button" class="btn5" data-cancel>Отмена</button>' : ''}
    <button type="submit" class="btn5 primary">${escapeHTML(label)}</button></div>`;
  dialog.replaceChildren(card);
  if (!wasOpen) dialog.showModal();
  const submit = card.querySelector('button[type=submit]');
  const cancel = card.querySelector('[data-cancel]');
  (card.querySelector('[data-initial-focus]') || cancel || submit).focus();
  if (cancel) cancel.onclick = () => dialog.close();
  dialog.oncancel = event => { if (submit.disabled) event.preventDefault(); };
  dialog.onclose = () => {
    if (dialog.open) return;
    dialog.replaceChildren();
    if (opener?.isConnected && !opener.disabled) opener.focus();
    else $('page5').focus({ preventScroll: true });
  };
  card.onsubmit = async event => {
    event.preventDefault();
    submit.disabled = true;
    if (cancel) cancel.disabled = true;
    try {
      if (!accept || await accept(card) !== false) {
        if (card.isConnected && dialog.open) dialog.close();
      }
    } catch (error) {
      if (card.isConnected) card.querySelector('.error5').textContent = errorText(error);
    } finally {
      submit.disabled = false;
      if (cancel) cancel.disabled = false;
    }
  };
}

function confirmAction(titleText, description, label, accept) {
  modal(titleText, '<p>' + escapeHTML(description) + '</p>', label, accept);
}

async function service(route) {
  const releasing = route === '/api/update/confirm';
  if (!(releasing ? otaLocked() && transport.hasToken() && !commandBusy : writeAllowed())) throw new DeviceError('Команда сейчас недоступна.');
  commandBusy = true;
  updateControls();
  try {
    return await transport.action(route, { confirmed: true });
  } catch (error) {
    if (error.uncertain && !otaLocked()) {
      holdWrites = true;
      void transport.sync();
    }
    throw error;
  } finally {
    commandBusy = false;
    updateControls();
  }
}

async function restartDevice(factory) {
  const uptime = liveStatus().system.uptimeSeconds;
  let reply;
  try {
    reply = await service(factory ? '/api/factory-reset' : '/api/reboot');
  } catch (error) {
    if (factory && error.uncertain) transport.setToken();
    throw error;
  }
  if (!reply?.ok || !reply?.pending) throw new DeviceError('Устройство не подтвердило постановку команды в очередь.', 0, true);
  if (factory) {
    transport.setToken();
    draftPages.clear();
    pageDirty = false;
    remoteChanged = false;
    manualDraft = undefined;
    scanResult = undefined;
    wifiProgress = '';
    resources.clear();
    renderPage(true);
  }
  waitingRestart = Number.isFinite(uptime) ? uptime : 0;
  holdWrites = true;
  setNotice(factory ? 'Принято · ожидается перезапуск. Для записи потребуется новый ключ из Serial.' :
    'Принято · ожидается перезапуск.');
  transport.stop();
  transport.start();
}

function bindAccess() {
  updateAuth();
  $('authButton').onclick = () => {
    if (transport.hasToken()) return transport.setToken();
    const group = start => '<div class="access-group">' + Array.from({ length: 8 }, (_, offset) => {
      const i = start + offset;
      return `<input type="password" aria-label="Знак ${i + 1} из 16" required maxlength="1" autocomplete="off"
        autocapitalize="off" spellcheck="false" ${i === 0 ? 'data-initial-focus' : ''}>`;
    }).join('') + '</div>';
    modal('Ключ доступа', `<p class="access-description">Введите или вставьте ключ из Serial.</p>
      <div class="access-meta"><span>16 знаков</span><span id="accessCount">0 / 16</span></div>
      <div id="accessInput" role="group" aria-label="Ключ">${group(0)}${group(8)}</div>
      <button type="button" class="btn5" id="accessReveal" aria-controls="accessInput" aria-pressed="false">Показать</button>`,
    'Использовать ключ', () => {
      const value = fields.map(field => field.value).join('');
      transport.setToken(value);
      fields.forEach(field => { field.value = ''; });
      setNotice('Ключ принят вкладкой. Устройство проверит его при первой команде.');
    });
    const fields = [...$('accessInput').querySelectorAll('input')];
    $('accessInput').closest('form').classList.add('access-card');
    function updateCount() {
      setText('accessCount', fields.filter(field => field.value).length + ' / 16');
    }
    function distribute(value, index) {
      const clean = value.replace(/[\s\-\u2010-\u2015\u2212]/g, '');
      if (!/^[a-f0-9]*$/i.test(clean) || clean.length > fields.length) return false;
      if (clean.length === fields.length) index = 0;
      for (const [offset, char] of [...clean].entries()) {
        if (fields[index + offset]) fields[index + offset].value = char;
      }
      if (clean) fields[Math.min(index + clean.length, fields.length - 1)].focus();
      updateCount();
      return true;
    }
    fields.forEach((field, i) => {
      field.onfocus = () => field.select();
      field.oninput = () => {
        const value = field.value;
        field.value = '';
        distribute(value, i);
      };
      field.onpaste = event => {
        event.preventDefault();
        distribute(event.clipboardData.getData('text'), i);
      };
      field.onkeydown = event => {
        if (!event.ctrlKey && !event.metaKey && !event.altKey && !event.isComposing) {
          const char = /^[a-f0-9]$/i.test(event.key) ? event.key :
            /^[а-яё]$/i.test(event.key) && /^Key[A-F]$/.test(event.code) ? event.code.slice(-1).toLowerCase() : '';
          if (char) {
            event.preventDefault();
            distribute(char, i);
            return;
          }
        }
        const offset = event.key === 'ArrowLeft' || event.key === 'Backspace' && !field.value ? -1 :
          event.key === 'ArrowRight' ? 1 : 0;
        if (offset && fields[i + offset]) {
          event.preventDefault();
          fields[i + offset].focus();
        }
      };
    });
    $('accessReveal').onclick = () => {
      const reveal = fields[0].type === 'password';
      fields.forEach(field => { field.type = reveal ? 'text' : 'password'; });
      $('accessReveal').setAttribute('aria-pressed', String(reveal));
      setText('accessReveal', reveal ? 'Скрыть' : 'Показать');
    };
  };
}

function bindMaintenance() {
  $('exportBtn').onclick = async () => {
    try {
      const data = await transport.get('/api/export');
      const url = URL.createObjectURL(new Blob([JSON.stringify(data, null, 2)], { type: 'application/json' }));
      const anchor = document.createElement('a');
      anchor.href = url;
      anchor.download = 'thermostat-export.json';
      anchor.click();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    } catch (error) { setNotice(errorText(error)); }
  };
  $('rebootBtn').onclick = () => confirmAction('Перезагрузка', 'Устройство перезапустится, связь временно прервётся.',
    'Перезапустить', () => restartDevice(false));
  $('factoryBtn').onclick = () => confirmAction('Заводской сброс',
    'Будут стёрты параметры климата и сети, MQTT, расписание, реестр датчиков, ключ доступа, циклы и архив графика в журнале. LittleFS с интерфейсом сохранится.',
    'Продолжить', () => {
      modal('Подтверждение сброса', '<p>Введите СБРОС, чтобы отправить команду.</p>' +
        input('factoryWord', 'Подтверждение', '', 'text', 'required autocomplete="off"'), 'Сбросить настройки', async () => {
        if ($('factoryWord').value !== 'СБРОС') throw new Error('Введите СБРОС.');
        await restartDevice(true);
      });
      return false;
    });
}

function bindAP() {
  $('apBtn').onclick = () => confirmAction('Включение точки доступа',
    'Термостат запустит защищённую точку доступа. Пароль будет показан в следующем окне.', 'Включить', async () => {
      const result = await service('/api/ap/enable');
      if (!result?.ok || !result.apPassword) throw new DeviceError('Реквизиты точки доступа не получены.', 0, true);
      modal('Реквизиты точки доступа', row('SSID', result.apSsid) + row('Адрес', result.apIp) +
        row('Пароль', result.apPassword) + '<p>После закрытия пароль исчезнет из этой вкладки.</p>', 'Готово');
      void refreshPage({ quiet: true });
      return false;
    });
}

function bindOTA() {
  if (!esp8266UI && recoveryAvailable === undefined && !uiTrial) {
    void fetch('/api/ota/status', {cache: 'no-store'}).then(response => {
      if (!response.ok) return;
      recoveryAvailable = true;
      if ($('otaContinue')) renderPage(true);
    }).catch(() => {});
  }
  $('otaBtn').onclick = openOTA;
  $('otaContinue').onclick = showUpload;
  $('otaObserve').onclick = () => {
    otaFormat = undefined;
    transport.observeOTA();
    updateControls();
    setNotice('Проверяем статус устройства. Команды обновления не отправляются.');
    void transport.sync();
  };
  $('releaseBtn').onclick = () => confirmAction('Снять блокировку OTA',
    'Термостат продолжит управлять реле согласно своему режиму. Во время записи устройство отклонит команду.',
    'Снять блокировку', async () => {
      const result = await service('/api/update/confirm');
      if (!result?.relayRestored) throw new DeviceError('Устройство не подтвердило снятие блокировки.');
      otaFormat = undefined;
      otaAttempted = false;
      setNotice('Снятие подтверждено устройством. Сверяем статус…');
      updateControls();
    });
}

function openOTA() {
  if (!writeAllowed()) return;
  const device = esp8266UI ? 'ESP8266' : shortDevice(liveStatus().system.device);
  otaChip = ({ ESP8266: 'esp8266', ESP32: 0, 'ESP32-C3': 5 })[device];
  if (otaChip === undefined) return setNotice('Не удалось определить профиль платы для обновления.');
  confirmAction('Обновление устройства', 'Вход в OTA принудительно выключит реле и закроет WebSocket. Подготовьте файл для ' + device + '.',
    'Войти в режим OTA', async () => {
      if (!writeAllowed()) throw new DeviceError('Состояние устройства изменилось.');
      commandBusy = true;
      updateControls();
      try {
        otaFormat = undefined;
        otaFormat = await transport.prepareOTA({ confirmed: true });
        otaAttempted = false;
        setNotice('Режим OTA открыт. Реле заблокировано.');
      } finally {
        commandBusy = false;
        updateControls();
        renderHome();
      }
      showUpload();
      return false;
    });
}

function showUpload() {
  if (!otaFormat || otaAttempted || !transport.inOTA() || !transport.hasToken()) return;
  const device = otaChip === 'esp8266' ? 'ESP8266' : otaChip === 5 ? 'ESP32-C3' : 'ESP32';
  modal('Обновление · OTA', `<p>Выберите образ, собранный для ${device}. Образ LittleFS заменит существующий интерфейс.</p>
    <label class="line5"><span>Тип образа</span><select id="imageType"><option value="fw">Прошивка</option>
    <option value="fs">LittleFS</option></select></label>
    <p><input id="imageFile" type="file" accept=".bin" required aria-label="Образ .bin"></p>
    <label class="line5" id="fsAck" hidden><span>Подтверждаю профиль и резервную копию LittleFS</span><input type="checkbox" id="fsAckBox"></label>
    <p role="status" id="imageStatus"></p>`, 'Загрузить образ', async () => {
    if (otaAttempted) throw new Error('Запрос уже отправлялся. Проверьте состояние устройства.');
    const file = $('imageFile').files[0], fs = $('imageType').value === 'fs';
    if (fs && !$('fsAckBox').checked) throw new Error('Подтвердите профиль образа и резервную копию LittleFS.');
    await validateOTAFile(file, fs, otaFormat, otaChip);
    commandBusy = otaAttempted = true;
    updateControls();
    setText('imageStatus', 'Идёт передача и запись образа. Оставьте вкладку открытой.');
    $('imageFile').disabled = $('imageType').disabled = true;
    try {
      await transport.uploadOTA(file, { confirmed: true, fs, format: otaFormat, chipId: otaChip });
      setNotice('Устройство сообщило о записи образа. Ожидается перезапуск. Используйте «Проверить» для чтения статуса.');
    } catch (error) {
      setText('imageStatus', 'Закройте окно и проверьте состояние на странице обновления.');
      setNotice(errorText(error));
      throw error;
    } finally {
      commandBusy = false;
      updateControls();
    }
  });
  $('imageType').onchange = () => { $('fsAck').hidden = $('imageType').value !== 'fs'; };
}
