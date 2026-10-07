
'use strict';
// Страница «Система»: время, сеть, прошивка, OTA, диагностика, опасная зона.
// Данные: /api/status (часы/система/сеть) и /api/wifi (форма сети).
(function () {
  const T = window.TH;
  let root = null;
  let wifiPollTimer = null;
  let wifiInfo = null;               // авторитетный источник AP-флага (/api/wifi)
  const q = (id) => root && root.querySelector('#' + id);

  // ------------------------------------------------------------------ время
  function renderClock(s) {
    const c = s.clock || {};
    const liveValid = s.clockLiveValid;
    const liveEpoch = s.clockLiveEpoch;
    const valid = (liveValid !== undefined) ? liveValid : c.valid;
    const epoch = (liveEpoch !== undefined) ? liveEpoch : c.epochUtc;
    T.state.clock.valid = !!valid;
    T.state.clock.epoch = valid ? (epoch || 0) : 0;
    if (c.utcOffsetMin !== undefined) T.state.clock.offsetMin = c.utcOffsetMin || 0;

    q('clockNow').textContent = T.state.clock.epoch ? T.dateTimeStr(T.state.clock.epoch) : '— время неизвестно —';
    q('clockSrcName').textContent = T.CLOCK_SOURCE_NAME[c.source] || (c.source || '—');
    q('clockLastNtp').textContent = c.lastNtpSyncUtc ? T.dateTimeStr(c.lastNtpSyncUtc) : (c.source === 'sntp' ? 'сейчас' : 'не было');

    let rtc = 'модуль не отвечает';
    if (c.rtcPresent) {
      if (c.rtcBadData) rtc = 'отвечает, но дата негодна';
      else if (c.rtcOscStopped) rtc = 'отвечает, осциллятор останавливался';
      else rtc = 'отвечает, время достоверно';
      if (c.rtcDriftValid) rtc += `, расхождение ${c.rtcDriftSeconds > 0 ? '+' : ''}${c.rtcDriftSeconds} с`;
      if (c.lastRtcCheckUtc) rtc += `, проверка ${T.timeStr(c.lastRtcCheckUtc)}`;
    }
    q('clockRtc').textContent = rtc;
    q('clockOffset').textContent = T.offsetStr(c.utcOffsetMin || 0);

    const warn = q('clockWarn');
    if (!c.valid) {
      let why = '';
      if (c.rtcBadData) why = 'RTC отвечает, но держит негодную дату';
      else if (!c.rtcPresent) why = 'модуль RTC DS3231 не отвечает';
      else if (c.source === 'none') why = 'нет ни RTC, ни сети';
      else why = 'источник времени недоступен';
      warn.hidden = false;
      warn.textContent = `Время неизвестно (${why}). Отопление и регулирование работают, но `
        + `расписание не действует: вместо него применяется ручная уставка. Даты в журнале `
        + `циклов и на графике недоступны.`;
    } else warn.hidden = true;
  }

  // --------------------------------------------------------------- система
  function renderSystem(s) {
    const sy = s.system || {};
    const wf = s.wifi || {};
    // AP-флаг берём из /api/wifi: снимок /api/status сообщает apActive=false,
    // когда STA подключён, хотя точка доступа при этом поднята. Именно по
    // /api/wifi старая UI решала, показывать ли карту настройки сети.
    const wg = wifiInfo || wf;
    q('firmware').textContent = sy.firmware || '—';
    q('uptime').textContent = T.fmtUptime(sy.uptimeSeconds || 0);

    const heapBytes = s.liveHeapBytes !== undefined ? s.liveHeapBytes : sy.freeHeap;
    q('heap').textContent = heapBytes ? `${(heapBytes / 1024).toFixed(1)} КБ` : '—';
    q('nvsInfo').textContent = sy.nvsHealthy
      ? `${sy.nvsWrites} записей / ${sy.nvsErases} стираний`
      : 'NVS недоступна';
    q('buildTime').textContent = sy.buildTime || '—';

    const mdns = wf.mdns || '';
    q('wifiNet').textContent = wf.connected
      ? `${wf.ip || '—'}${mdns ? ` · http://${mdns}.local` : ''}`
      : '—';

    const apRow = q('apRow');
    if (apRow) {
      apRow.hidden = !wg.apActive;
      if (wg.apActive) q('apInfo').textContent = `${wg.apSsid} \u2192 ${wg.apIp}`;
    }
    // Карта НАСТРОЙКИ сети видна ТОЛЬКО когда страница открыта через точку
    // доступа (как в исходном UI): настроить сеть можно лишь из AP, а из
    // обычной сети к ней ведёт кнопка «Изменить сеть».
    const wc = q('wifiCard');
    if (wc) wc.hidden = !(wg.apActive && location.hostname === wg.apIp);

    const ns = q('netStatus'), nsText = q('netStatusText');
    if (wf.connected) {
      ns.dataset.state = 'ok';
      nsText.textContent = `подключено к «${wf.ssid}», IP ${wf.ip}` + (wg.apActive ? ' (точка доступа также доступна)' : '');
    } else if (wf.ssid) {
      ns.dataset.state = 'bad';
      nsText.textContent = wf.wlStatus && wf.wlStatus !== 'IDLE' && wf.wlStatus !== 'подключено'
        ? `не подключено к «${wf.ssid}»: ${wf.wlStatus}` + (wf.fails ? `, попыток: ${wf.fails}` : '')
          + (wg.apActive ? ' · настройка доступна через точку доступа' : '')
        : `не подключено к «${wf.ssid}»` + (wg.apActive ? ' · настройка доступна через точку доступа' : '');
    } else {
      ns.dataset.state = 'warn';
      nsText.textContent = 'сеть не настроена';
    }

    // Диагностика датчиков: единственный источник — system.diagnostics.
    const sen = s.sensors || {};
    const ds = (s.system && s.system.diagnostics) || s.diagnostics || {};
    const hasSen = typeof sen.online0 === 'boolean';
    const healthy = hasSen ? [0, 1].filter((i) => sen['online' + i] && sen['valid' + i]).length : null;
    const crc = ds.crcErrors ?? 0, bus = ds.busErrors ?? 0, resets = ds.powerOnResets ?? 0, stuck = ds.stuckTrips ?? 0;
    const faults = crc + bus + resets + stuck;
    let diagText;
    if (!hasSen) diagText = 'нет данных';
    else {
      diagText = `Исправно ${healthy}`;
      if (faults > 0) {
        diagText += ` · CRC: ${crc} · обрыв: ${bus} · перезапуск: ${resets} · залипаний: ${stuck} (с перезагрузки)`;
      }
      if ((ds.stuckFalseAlarms ?? 0) > 0) diagText += ` · ложных тревог: ${ds.stuckFalseAlarms}`;
    }
    const diagEl = q('sensorDiag');
    diagEl.textContent = diagText;
    diagEl.className = hasSen ? (healthy < 2 ? 'diag-bad' : '') : 'diag-none';
  }

  // ------------------------------------------------------------------ Wi-Fi
  async function loadWifiForm() {
    try {
      const w = await T.getJSON('/api/wifi');
      wifiInfo = w;                       // AP-флаг и mDNS — авторитетно отсюда
      if (w.ssid) q('ssid').value = w.ssid;
      q('wifiHost').value = w.mdns || 'thermostat';
      // При TH_MDNS_USE=0 /api/wifi отдаёт пустой mdnsUrl — поле скрывается.
      q('wifiHostRow').hidden = !w.mdnsUrl;
      q('passHint').textContent = w.hasPassword
        ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
        : 'Пароль не задан. Введите его или отметьте «сеть без пароля».';
      if (T.state.last) live(T.state.last);
    } catch (e) { }
  }

  function fillNetworks(list) {
    const box = q('ssidList');
    const best = new Map();
    for (const n of list) {
      const prev = best.get(n.ssid);
      if (!prev || n.rssi > prev.rssi) best.set(n.ssid, n);
    }
    const items = [...best.values()].sort((a, b) => b.rssi - a.rssi);
    box.innerHTML = items.map((n) => {
      const lock = n.secure ? '\u{1F512}' : '';
      const bars = n.rssi > -60 ? '\u2582\u2584\u2586' : (n.rssi > -75 ? '\u2582\u2584' : '\u2582');
      return `<option value="${T.esc(n.ssid)}">${lock} ${bars} ${n.rssi} dBm, канал ${n.channel}</option>`;
    }).join('');
    wifiChannels = {};
    for (const n of items) wifiChannels[n.ssid] = n.channel;
    q('scanState').textContent = items.length
      ? `Найдено сетей: ${items.length}. Имя можно ввести и вручную.`
      : 'Сети не найдены (точка доступа может мешать скану). Введите имя сети вручную.';
  }

  let wifiChannels = {};
  async function scanWifi() {
    const box = q('scanState');
    box.textContent = 'Сканирование…';
    let lastErr = '';
    for (let attempt = 0; attempt < 20; attempt++) {
      try {
        const r = await T.getJSON('/api/wifi/scan');
        if (!r.scanning) {
          fillNetworks(r.networks || []);
          box.textContent = r.error === 'scan failed'
            ? 'Скан не удался (чип не ответил) — укажите имя сети вручную'
            : (r.error ? 'Сеть не найдена: ' + r.error + ' (укажите имя вручную)' : 'Найдено: ' + (r.networks || []).length);
          return;
        }
        lastErr = '';
        box.textContent = 'Сканирование…';
      } catch (e) {
        lastErr = e.message;
        box.textContent = 'Сканирование… (ожидание, сеть временно недоступна)';
      }
      await new Promise((res) => setTimeout(res, 1500));
    }
    box.textContent = 'Сканирование не завершилось' + (lastErr ? ': ' + lastErr : '') + ' — укажите имя сети вручную';
  }

  function stopWifiPoll() { if (wifiPollTimer) { clearInterval(wifiPollTimer); wifiPollTimer = null; } }
  function startWifiPoll() {
    stopWifiPoll();
    let waited = 0;
    const box = q('wifiSaveState');
    wifiPollTimer = setInterval(async () => {
      waited += 2000;
      try {
        const w = await T.getJSON('/api/wifi');
        if (w.connected) {
          stopWifiPoll();
          // [BUG-061] Адрес берётся из ответа устройства, а не из константы: имя mDNS
          // задаётся пользователем (поле может быть изменено на этой же
          // странице), и подсказка с чужим именем отправляет владельца в
          // никуда — так и случилось на стенде 07.10.2026 с именем «th».
          const mdnsUrl = w.mdns ? '<b>http://' + T.esc(w.mdns) + '.local</b> или ' : '';
          box.innerHTML = '<b class="ok">Подключено.</b> IP: ' + w.ip
            + '. Откройте ' + mdnsUrl + '<b>http://' + w.ip + '</b>.'
            + (w.apActive ? ' Точка доступа ' + w.apSsid + ' остаётся доступна.' : '');
          T.toast('Устройство подключилось к сети', 'ok');
          loadWifiForm();
          return;
        }
        box.textContent = `Подключение к «${w.ssid}»… ${Math.round(waited / 1000)} с (${(w.state || '').toLowerCase()})`;
        if (w.fails > 0 && w.wlStatus && w.wlStatus !== 'IDLE' && w.wlStatus !== 'скан завершён') {
          box.textContent += ` — последняя ошибка: ${w.wlStatus} (попыток: ${w.fails})`;
        }
      } catch (e) {
        if (waited > 20000) {
          stopWifiPoll();
          // Имя тоже из поля формы, а не константа: к этому моменту устройство
          // уже ушло в домашнюю сеть, прочитать у него фактическое имя нельзя,
          // но в поле лежит то, что владелец только что сохранил. Раньше здесь
          // стояло «thermostat.local» при любом имени и подсказка не работала.
          const host = q('wifiHost').value.trim() || 'thermostat';
          box.innerHTML = 'Устройство перестало отвечать по адресу точки доступа. Скорее всего, оно '
            + 'уже подключилось к роутеру: подключитесь к домашней сети и откройте '
            + '<b>http://' + T.esc(host) + '.local</b> или найдите IP в списке клиентов роутера.';
        }
      }
    }, 2000);
  }

  async function saveWifi() {
    const ssid = q('ssid').value.trim();
    const pass = q('wifiPass').value;
    const host = q('wifiHost').value.trim() || 'thermostat';
    const st = q('wifiSaveState');
    if (!ssid) {
      st.textContent = 'Укажите имя сети (SSID). Если сеть открытая, нажмите «Сохранить» с пустым паролем.';
      return;
    }
    const body = { ssid, hostname: host };
    if (wifiChannels && wifiChannels[ssid]) body.staChannel = wifiChannels[ssid];
    if (pass) body.password = pass;
    else if (q('wifiOpen').checked) body.password = '';
    st.textContent = 'Сохранение…';
    try {
      await T.putJSON('/api/settings', body);
      st.innerHTML = '<b>Сохранено.</b> Подключение к сети… Состояние — в строке статуса выше.';
      T.toast('Настройки сети сохранены, подключаемся…', 'ok');
      startWifiPoll();
    } catch (e) { st.textContent = 'Ошибка сохранения: ' + e.message; }
  }

  async function changeWifi() {
    const st = q('changeWifiState');
    st.hidden = false;
    st.textContent = 'Поднимаем точку доступа…';
    try {
      const r = await T.post('/api/ap/enable');
      if (!r.apActive) { st.textContent = 'Не удалось поднять точку доступа. Смотрите журнал в Serial.'; return; }
      st.innerHTML = 'Подключитесь к сети <b>' + r.apSsid + '</b> и откройте <b>' + r.apIp + '</b> '
        + '(пароль: <b>' + r.apPassword + '</b>). Карточка «Сеть» появится там сама.';
      T.toast('Точка доступа поднята: ' + r.apSsid, 'ok');
    } catch (e) { st.textContent = 'Ошибка: ' + e.message; }
  }

  function togglePassVisibility() {
    const inp = q('wifiPass'), btn = q('btnShowPass');
    const show = inp.type === 'password';
    inp.type = show ? 'text' : 'password';
    btn.textContent = show ? 'Скрыть' : 'Показать';
    btn.setAttribute('aria-pressed', show ? 'true' : 'false');
    inp.focus();
    try { const n = inp.value.length; inp.setSelectionRange(n, n); } catch (e) { }
  }

  // ------------------------------------------------------------------- OTA
  async function openOta() {
    if (!T.getToken()) {
      const v = await T.askToken();
      if (!v) return;
      T.setToken(v);
    }
    try {
      const r = await fetch('/update', { headers: T.authHeaders(), cache: 'no-store' });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      T.openHtmlModal('', await r.text());
    } catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }

  function live(s) {
    if (!root) return;
    renderClock(s);
    renderSystem(s);
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Время</h2>
        <div class="value sm" id="clockNow">—</div>
        <div class="kv"><span>Источник времени</span><b id="clockSrcName">—</b></div>
        <div class="kv"><span>Последняя синхронизация NTP</span><b id="clockLastNtp">—</b></div>
        <div class="kv"><span>RTC DS3231</span><b id="clockRtc">—</b></div>
        <div class="kv"><span>Смещение относительно UTC</span><b id="clockOffset">—</b></div>
        <div class="banner warn" id="clockWarn" hidden></div>
      </section>

      <section class="card span2">
        <h2>Сеть Wi-Fi</h2>
        <div class="netstatus" id="netStatus" data-state="idle">
          <span class="dot"></span><span id="netStatusText">состояние неизвестно</span>
        </div>
        <div class="kv"><span>IP / mDNS</span><b id="wifiNet">—</b></div>
        <div class="kv" id="apRow" hidden><span>Резервная точка</span><b id="apInfo">—</b></div>

        <div id="wifiCard" hidden>
          <div class="banner warn">Настройка сети доступна через точку доступа.
            Подключитесь к сети устройства и откройте её адрес.</div>
          <div class="ctrl">
            <label for="ssid">Сеть (SSID)</label>
            <div class="ctrl-row">
              <input type="text" id="ssid" class="netinput" list="ssidList" autocomplete="off"
                     placeholder="выберите или введите имя сети">
              <datalist id="ssidList"></datalist>
              <button id="btnScan" class="btn sm" type="button">Сканировать</button>
            </div>
            <div class="row small" id="scanState"></div>
          </div>
          <div class="ctrl">
            <label for="wifiPass">Пароль сети</label>
            <div class="ctrl-row">
              <input type="password" id="wifiPass" class="netinput" autocomplete="off"
                     placeholder="оставьте пустым, чтобы не менять">
              <button id="btnShowPass" class="btn sm" type="button" aria-pressed="false">Показать</button>
            </div>
            <label class="check"><input type="checkbox" id="wifiOpen"> сеть без пароля (стирает сохранённый)</label>
            <div class="row small" id="passHint"></div>
          </div>
          <div class="ctrl" id="wifiHostRow" hidden>
            <label for="wifiHost">Имя устройства (mDNS)</label>
            <input type="text" id="wifiHost" class="netinput" autocomplete="off" placeholder="thermostat">
          </div>
          <div class="btnrow"><button id="btnWifiSave" class="btn primary">Сохранить и подключиться</button></div>
          <div class="row small" id="wifiSaveState">Настройки сети сохраняются в NVS. Устройство продолжит работать автономно, пока подключается.</div>
        </div>

        <div class="btnrow" style="margin-top:12px"><button id="btnChangeWifi" class="btn">Изменить сеть</button></div>
        <div class="row small" id="changeWifiState" hidden></div>
      </section>

      <section class="card span2">
        <h2>Прошивка</h2>
        <div class="kv"><span>Прошивка</span><b id="firmware">—</b></div>
        <div class="kv"><span>Web UI</span><b id="uiVersion">—</b></div>
        <div class="kv"><span>Сборка прошивки</span><b id="buildTime">—</b></div>
        <div class="kv"><span>Uptime</span><b id="uptime">—</b></div>
        <div class="kv"><span>Свободная память</span><b id="heap">—</b></div>
        <div class="kv"><span>Записи в Flash</span><b id="nvsInfo">—</b></div>
      </section>

      <section class="card span2">
        <h2>Диагностика</h2>
        <div class="kv"><span>Датчики</span><b id="sensorDiag">—</b></div>
      </section>

      <section class="card span2">
        <h2>Обновление и сервис</h2>
        <div class="btnrow">
          <button id="btnUpdate" class="btn" type="button">Обновить прошивку (OTA)</button>
          <button id="btnExport" class="btn">Скачать данные (JSON)</button>
        </div>
        <div class="row small">Выгрузка содержит настройки, датчики, историю циклов и счётчики
          износа Flash. При прошивке реле принудительно выключается; после установки устройство
          перезагрузится и вернётся к работе само.</div>
      </section>

      <section class="card danger span2">
        <h2>Опасная зона</h2>
        <div class="btnrow">
          <button id="btnReboot" class="btn warn">Перезагрузить ESP</button>
          <button id="btnFactory" class="btn bad">Заводские настройки</button>
        </div>
        <div class="row small">Reboot и factory reset выполняются ядром в следующем проходе цикла, а не обработчиком HTTP.</div>
      </section>`;

    q('uiVersion').textContent = 'v' + T.UI_VERSION;

    q('btnScan').addEventListener('click', scanWifi);
    q('btnWifiSave').addEventListener('click', saveWifi);
    q('btnShowPass').addEventListener('click', togglePassVisibility);
    q('btnChangeWifi').addEventListener('click', changeWifi);
    q('btnUpdate').addEventListener('click', openOta);
    q('btnReboot').addEventListener('click', reboot);
    q('btnFactory').addEventListener('click', factory);
    q('btnExport').addEventListener('click', () => {
      const a = document.createElement('a');
      a.href = '/api/export'; a.download = 'thermostat-export.json';
      document.body.appendChild(a); a.click(); document.body.removeChild(a);
      T.toast('Выгрузка началась');
    });

    if (T.state.last) live(T.state.last);
    loadWifiForm();
  }

  async function reboot() {
    if (!confirm('Перезагрузить ESP?')) return;
    try { await T.post('/api/reboot'); T.toast('Перезагрузка…', 'warn'); }
    catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }
  async function factory() {
    if (!confirm('Сбросить ВСЕ настройки, адреса датчиков и историю циклов?')) return;
    if (!confirm('Точно? Действие необратимо.')) return;
    try { await T.post('/api/factory-reset'); T.toast('Сброс выполнен, ожидается перезагрузка…', 'warn'); }
    catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }

  function unmount() { stopWifiPoll(); root = null; }

  T.register('system', { mount, unmount, live });
})();
