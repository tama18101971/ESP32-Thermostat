'use strict';
// Страница «Система» (UI 3.x): время, сеть, прошивка, OTA, опасная зона.
// Диагностика датчиков со «Системы» убрана (дублировала карточку датчика) —
// счётчики неисправностей показывает страница «Датчики».
//
// AP-флаг берём ТОЛЬКО из /api/wifi: снимок /api/status сообщает
// apActive=false, когда STA подключён, хотя точка доступа при этом поднята
// (проверено на стенде 07.10.2026). Карта настройки сети видна, только когда
// страница открыта через точку доступа — иначе уйти из домашней сети в
// настройку было бы нечем.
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

    T.setText(q('clockNow'), T.state.clock.epoch ? T.dateTimeStr(T.state.clock.epoch) : '— время неизвестно —');
    T.setText(q('clockSrcName'), T.CLOCK_SOURCE_NAME[c.source] || (c.source || '—'));
    T.setText(q('clockLastNtp'), c.lastNtpSyncUtc ? T.dateTimeStr(c.lastNtpSyncUtc) : (c.source === 'sntp' ? 'сейчас' : 'не было'));

    let rtc = 'модуль не отвечает';
    if (c.rtcPresent) {
      if (c.rtcBadData) rtc = 'отвечает, но дата негодна';
      else if (c.rtcOscStopped) rtc = 'отвечает, осциллятор останавливался';
      else rtc = 'отвечает, время достоверно';
      if (c.rtcDriftValid) rtc += `, расхождение ${c.rtcDriftSeconds > 0 ? '+' : ''}${c.rtcDriftSeconds} с`;
      if (c.lastRtcCheckUtc) rtc += `, проверка ${T.timeStr(c.lastRtcCheckUtc)}`;
    }
    T.setText(q('clockRtc'), rtc);
    T.setText(q('clockOffset'), T.offsetStr(c.utcOffsetMin || 0));

    const warn = q('clockWarn');
    if (!c.valid) {
      let why = '';
      if (c.rtcBadData) why = 'RTC отвечает, но держит негодную дату';
      else if (!c.rtcPresent) why = 'модуль RTC DS3231 не отвечает';
      else if (c.source === 'none') why = 'нет ни RTC, ни сети';
      else why = 'источник времени недоступен';
      warn.hidden = false;
      T.setText(warn, `Время неизвестно (${why}). Отопление и регулирование работают, но `
        + `расписание не действует: вместо него применяется ручная уставка. Даты в журнале `
        + `циклов и на графике недоступны.`);
    } else warn.hidden = true;
  }

  // --------------------------------------------------------------- система
  function renderSystem(s) {
    const sy = s.system || {};
    const wf = s.wifi || {};
    const wg = wifiInfo || wf;   // AP-флаг — только /api/wifi (см. шапку файла)
    T.setText(q('firmware'), sy.firmware || '—');
    T.setText(q('uptime'), T.fmtUptime(sy.uptimeSeconds || 0));

    const heapBytes = s.liveHeapBytes !== undefined ? s.liveHeapBytes : sy.freeHeap;
    T.setText(q('heap'), heapBytes ? `${(heapBytes / 1024).toFixed(1)} КБ` : '—');
    T.setText(q('nvsInfo'), sy.nvsHealthy
      ? `${sy.nvsWrites} записей / ${sy.nvsErases} стираний`
      : 'NVS недоступна');
    T.setText(q('buildTime'), sy.buildTime || '—');

    const db = q('diagBadge');
    if (db) {
      if (!sy.nvsHealthy) {
        db.className = 'badge safe';
        T.setText(db, 'NVS СБОЙ');
      } else {
        db.className = 'badge normal';
        T.setText(db, 'НОРМА');
      }
    }

    // [UI 3.3.4/3.7.15] Ссылка .local — при реально включённом mDNS:
    // mdnsUrl пуст при TH_MDNS_USE=0 (ESP8266), и строка не должна
    // рекламировать адрес, который не резолвится. Поле имени скрыто
    // по тому же признаку (wifiHostRow ниже).
    // mdnsUrl есть в /api/wifi (wifiInfo), а имя хоста передаётся
    // и в snapshot (wf.mdns / sy.mdns).
    const host = wf.mdns || wg.mdns || (sy && sy.mdns) || '';
    const hasMdns = wg.mdnsUrl !== undefined ? !!wg.mdnsUrl : (host !== '');
    const mdns = (hasMdns && host) ? host : '';
    T.setText(q('wifiNet'), wf.connected
      ? `${wf.ip || '—'}${mdns ? ` · http://${mdns}.local` : ''}`
      : '—');

    const apRow = q('apRow');
    if (apRow) {
      apRow.hidden = !wg.apActive;
      if (wg.apActive) T.setText(q('apInfo'), wg.apSsid + ' ' + String.fromCharCode(0x2192) + ' ' + wg.apIp);
    }
    const isAp = !!(wg.apActive && location.hostname === wg.apIp);
    const wc = q('wifiCard');
    if (wc) wc.hidden = !isAp;
    const btnChange = q('btnChangeWifi');
    if (btnChange && btnChange.parentElement) {
      btnChange.parentElement.hidden = isAp;
    }

    const ns = q('netStatus'), nsText = q('netStatusText');
    if (wf.connected) {
      ns.dataset.state = 'ok';
      T.setText(nsText, `подключено к «${wf.ssid}», IP ${wf.ip}` + (wg.apActive ? ' (точка доступа также доступна)' : ''));
    } else if (wf.ssid) {
      ns.dataset.state = 'bad';
      T.setText(nsText, wf.wlStatus && wf.wlStatus !== 'IDLE' && wf.wlStatus !== 'подключено'
        ? `не подключено к «${wf.ssid}»: ${wf.wlStatus}` + (wf.fails ? `, попыток: ${wf.fails}` : '')
          + (wg.apActive ? ' · настройка доступна через точку доступа' : '')
        : `не подключено к «${wf.ssid}»` + (wg.apActive ? ' · настройка доступна через точку доступа' : ''));
    } else {
      ns.dataset.state = 'warn';
      T.setText(nsText, 'сеть не настроена');
    }

    // Диагностика датчиков со «Системы» УДАЛЕНА (находка владельца 19.10.2026:
    // дублировала карточку датчика). Счётчики неисправностей показывает
    // страница «Датчики»: поканальные — в «Подробно» карточки, системные —
    // строкой-предупреждением, и только когда что-то случилось.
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
      T.setText(q('passHint'), w.hasPassword
        ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
        : 'Пароль не задан. Введите его или отметьте «сеть без пароля».');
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
    // Эмодзи замка и уровни сигнала — ТОЛЬКО по кодам (String.fromCodePoint /
    // fromCharCode): буквальный символ в JS уже переживал перекодировку.
    box.innerHTML = items.map((n) => {
      const lock = n.secure ? String.fromCodePoint(0x1F512) : '';
      const bars = n.rssi > -60 ? String.fromCharCode(0x2582, 0x2584, 0x2586) : (n.rssi > -75 ? String.fromCharCode(0x2582, 0x2584) : String.fromCharCode(0x2582));
      return `<option value="${T.esc(n.ssid)}">${lock} ${bars} ${n.rssi} dBm, канал ${n.channel}</option>`;
    }).join('');
    wifiChannels = {};
    for (const n of items) wifiChannels[n.ssid] = n.channel;
    T.setText(q('scanState'), items.length
      ? `Найдено сетей: ${items.length}. Имя можно ввести и вручную.`
      : 'Сети не найдены (точка доступа может мешать скану). Введите имя сети вручную.');
  }

  let wifiChannels = {};
  // Скан неблокирующий на устройстве: POST /api/wifi/scan отвечает
  // {scanning:true}, пока чип перебирает каналы (на это время точка доступа
  // почти не отвечает — отдельные таймауты опроса нормальны).
  // [AUD-003] Запрос идёт методом POST с токеном: скан меняет состояние
  // радио (останавливает ответы точки доступа, приостанавливает BLE-скан),
  // поэтому он не может быть открытым для любого, кто видит HTTP-порт.
  async function scanWifi() {
    const box = q('scanState');
    T.setText(box, 'Сканирование…');
    let lastErr = '';
    for (let attempt = 0; attempt < 20; attempt++) {
      try {
        const r = await T.post('/api/wifi/scan');
        if (!r.scanning) {
          fillNetworks(r.networks || []);
          T.setText(box, r.error === 'scan failed'
            ? 'Скан не удался (чип не ответил) — укажите имя сети вручную'
            : (r.error ? 'Сеть не найдена: ' + r.error + ' (укажите имя вручную)' : 'Найдено: ' + (r.networks || []).length));
          return;
        }
        lastErr = '';
        T.setText(box, 'Сканирование…');
      } catch (e) {
        lastErr = e.message;
        if (e.authCancelled || (e.message && e.message.includes('401'))) {
          T.setText(box, 'Сканирование отменено: требуется ключ доступа');
          return;
        }
        T.setText(box, 'Сканирование… (ожидание, сеть временно недоступна)');
      }
      await new Promise((res) => setTimeout(res, 1500));
    }
    T.setText(box, 'Сканирование не завершилось' + (lastErr ? ': ' + lastErr : '') + ' — укажите имя сети вручную');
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
          // Адрес берётся из ответа устройства, а не из константы: имя mDNS
          // задаётся пользователем на этой же странице (BUG-061).
          const mdnsUrl = w.mdns ? '<b>http://' + T.esc(w.mdns) + '.local</b> или ' : '';
          box.innerHTML = '<b class="ok">Подключено.</b> IP: ' + w.ip
            + '. Откройте ' + mdnsUrl + '<b>http://' + w.ip + '</b>.'
            + (w.apActive ? ' Точка доступа ' + w.apSsid + ' остаётся доступна.' : '');
          T.toast('Устройство подключилось к сети', 'ok');
          loadWifiForm();
          return;
        }
        T.setText(box, `Подключение к «${w.ssid}»… ${Math.round(waited / 1000)} с (${(w.state || '').toLowerCase()})`
          + ((w.fails > 0 && w.wlStatus && w.wlStatus !== 'IDLE' && w.wlStatus !== 'скан завершён')
              ? ` — последняя ошибка: ${w.wlStatus} (попыток: ${w.fails})` : ''));
      } catch (e) {
        if (waited > 20000) {
          stopWifiPoll();
          // Имя из поля формы: устройство уже ушло в домашнюю сеть, и фактическое
          // имя у него прочитать нельзя — но в поле лежит сохранённое.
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
      T.setText(st, 'Укажите имя сети (SSID). Если сеть открытая, нажмите «Сохранить» с пустым паролем.');
      return;
    }
    const body = { ssid, hostname: host };
    if (wifiChannels && wifiChannels[ssid]) body.staChannel = wifiChannels[ssid];
    if (pass) body.password = pass;
    else if (q('wifiOpen').checked) body.password = '';
    T.setText(st, 'Сохранение…');
    try {
      await T.putJSON('/api/settings', body);
      st.innerHTML = '<b>Сохранено.</b> Подключение к сети… Состояние — в строке статуса выше.';
      T.toast('Настройки сети сохранены, подключаемся…', 'ok');
      startWifiPoll();
    } catch (e) { T.setText(st, 'Ошибка сохранения: ' + e.message); }
  }

  async function changeWifi() {
    const st = q('changeWifiState');
    st.hidden = false;
    st.className = 'banner warn';
    st.style.marginTop = '0.75rem';
    T.setText(st, 'Поднимаем точку доступа…');
    try {
      const r = await T.post('/api/ap/enable');
      if (!r.apActive) {
        st.className = 'banner bad';
        T.setText(st, 'Не удалось поднять точку доступа. Смотрите журнал в Serial.');
        return;
      }
      const ssid = r.apSsid || (wifiInfo && wifiInfo.apSsid) || 'устройства';
      const ip = r.apIp || '192.168.4.1';
      const pass = r.apPassword ? ' (пароль: <b>' + T.esc(r.apPassword) + '</b>)' : '';
      st.innerHTML = 'Настройка сети доступна через точку доступа. Подключитесь к сети <b>«'
        + T.esc(ssid) + '»</b>' + pass + ' и откройте адрес <b>http://' + ip + '</b>.';
      T.toast('Точка доступа поднята: ' + ssid, 'ok');
    } catch (e) {
      st.className = 'banner bad';
      T.setText(st, 'Ошибка: ' + e.message);
    }
  }

  function togglePassVisibility() {
    const inp = q('wifiPass'), btn = q('btnShowPass');
    const show = inp.type === 'password';
    inp.type = show ? 'text' : 'password';
    T.setText(btn, show ? 'Скрыть' : 'Показать');
    btn.setAttribute('aria-pressed', show ? 'true' : 'false');
    inp.focus();
    try { const n = inp.value.length; inp.setSelectionRange(n, n); } catch (e) { }
  }

  // -------------------------------------------------------------------- MQTT
  // Карточка «MQTT / Home Assistant». Пароль брокера НИКОГДА не показывается:
  // устройство отдаёт только признак hasPassword, поле всегда пустое и означает
  // «не менять». Статус опрашивается отдельно (/api/mqtt) — в /api/status полей
  // MQTT нет намеренно, чтобы не раздувать самый большой документ.
  let mqttInfo = null;
  let mqttPollTimer = null;
  // Свёрнутая карточка оставляет на виду только статус, «включить MQTT» и
  // «Сохранить»; выбор состояния зоны настроек живёт в localStorage.
  const MQTT_DETAILS_KEY = 'th.mqttDetails';

  function renderMqttStatus(m) {
    const el = q('mqttStatus'), txt = q('mqttStatusText');
    if (!el) return;
    const host = m.host ? `${m.host}:${m.port}` : '—';
    if (!m.enabled) {
      el.dataset.state = 'idle';
      T.setText(txt, 'MQTT выключен');
    } else if (m.connected) {
      el.dataset.state = 'ok';
      T.setText(txt, `подключено к ${host}`);
    } else {
      el.dataset.state = 'warn';
      T.setText(txt, `не подключено (${m.state || 'idle'}) — ${host}`);
    }
  }

  async function loadMqttForm() {
    try {
      const m = await T.getJSON('/api/mqtt');
      mqttInfo = m;
      // Устройство без MQTT в сборке (ESP8266, TH_MQTT_USE=0): карточку убираем
      // целиком — настраивать нечего, а «выключено» вводило бы в заблуждение.
      if (m.supported === false) {
        const card = q('mqttCard');
        if (card) card.remove();
        stopMqttPoll();
        return;
      }
      q('mqttEnabled').checked = !!m.enabled;
      q('mqttHost').value = m.host || '';
      q('mqttPort').value = m.port || 1883;
      q('mqttUser').value = m.user || '';
      q('mqttPrefix').value = m.prefix || 'homeassistant';
      q('mqttPass').value = '';
      T.setText(q('mqttPassHint'), m.hasPassword
        ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
        : 'Пароль не задан.');
      renderMqttStatus(m);
    } catch (e) { }
  }

  function stopMqttPoll() { if (mqttPollTimer) { clearInterval(mqttPollTimer); mqttPollTimer = null; } }
  function startMqttPoll() {
    stopMqttPoll();
    mqttPollTimer = setInterval(async () => {
      try { renderMqttStatus(await T.getJSON('/api/mqtt')); } catch (e) { }
    }, 10000);
  }

  function toggleMqttPass() {
    const inp = q('mqttPass'), btn = q('btnMqttShowPass');
    const show = inp.type === 'password';
    inp.type = show ? 'text' : 'password';
    T.setText(btn, show ? 'Скрыть' : 'Показать');
    btn.setAttribute('aria-pressed', show ? 'true' : 'false');
    inp.focus();
    try { const n = inp.value.length; inp.setSelectionRange(n, n); } catch (e) { }
  }

  function applyMqttDetails(open) {
    const btn = q('btnMqttDetails'), box = q('mqttDetails');
    if (!btn || !box) return;
    box.hidden = !open;
    btn.setAttribute('aria-expanded', open ? 'true' : 'false');
  }

  function toggleMqttDetails() {
    const open = q('btnMqttDetails').getAttribute('aria-expanded') !== 'true';
    applyMqttDetails(open);
    try { open ? localStorage.setItem(MQTT_DETAILS_KEY, '1') : localStorage.removeItem(MQTT_DETAILS_KEY); } catch (e) { }
  }

  async function saveMqtt() {
    const st = q('mqttSaveState');
    const body = {
      host: q('mqttHost').value.trim(),
      port: parseInt(q('mqttPort').value, 10) || 1883,
      user: q('mqttUser').value.trim(),
      prefix: q('mqttPrefix').value.trim() || 'homeassistant',
      enabled: q('mqttEnabled').checked,
    };
    const pass = q('mqttPass').value;
    if (pass) body.password = pass;   // пустое поле = пароль не меняем
    T.setText(st, 'Сохранение…');
    try {
      await T.putJSON('/api/mqtt', body);
      st.innerHTML = '<b>Сохранено.</b> Реквизиты применяются сразу; запись в Flash — через 5 с.';
      T.toast('Настройки MQTT сохранены', 'ok');
      q('mqttPass').value = '';
      setTimeout(loadMqttForm, 1500);
      // [находка владельца 19.10.2026] Снимок обновляется и после записи MQTT
      // во Flash: счётчик «Записи в Flash» на «Системе» не ждёт 30-секундный опрос.
      setTimeout(() => T.refreshStatus(), 6500);
    } catch (e) { T.setText(st, 'Ошибка сохранения: ' + e.message); }
  }

  // ------------------------------------------------------------------- OTA
  async function openOta() {
    if (!T.getToken()) {
      const v = await T.askToken();
      if (!v) return;
      T.setToken(v);
    }
    try {
      // [AUD-014] 401 обрабатывается так же, как в остальных запросах: токен
      // мог устареть (секрет сменился при обновлении прошивки) — тогда
      // спрашиваем новый и повторяем. Раньше здесь был голый тост
      // «Ошибка: HTTP 401», из-за которого кнопка выглядела нерабочей.
      const r = await T.fetchAuth('/update', { cache: 'no-store' });
      if (r.status === 503) {
        T.toast('Обновление этой прошивки доступно через USB.', 'warn');
        return;
      }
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
      <!-- [RA-008] Поля пароля живут вне <form> (сохранение — JS-обработчиками),
           и браузер помечал это подсказкой в консоли. Форма-владелец скрыта и
           ничего не отправляет: onsubmit всегда false, ассоциация — атрибутом
           form= у самих полей. -->
      <form id="pwForm" onsubmit="return false" hidden></form>
      <div class="grid">
      <section class="card span6">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-system"></use></svg>
            <span>Прошивка и диагностика</span>
          </div>
          <span class="badge normal" id="diagBadge">НОРМА</span>
        </div>
        <div class="kv"><span>Прошивка</span><b id="firmware">—</b></div>
        <div class="kv"><span>Web UI</span><b id="uiVersion">—</b></div>
        <div class="kv"><span>Сборка прошивки</span><b id="buildTime">—</b></div>
        <div class="kv"><span>Uptime</span><b id="uptime">—</b></div>
        <div class="kv"><span>Свободная память</span><b id="heap">—</b></div>
        <div class="kv"><span>Записи в Flash</span><b id="nvsInfo">—</b></div>
      </section>

      <section class="card span6">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-clock"></use></svg>
            <span>Системное время</span>
          </div>
        </div>
        <div class="value sm" id="clockNow" style="font-size: 1.5rem; margin: 0.25rem 0 0.75rem; color: var(--accent); font-family: monospace;">—</div>
        <div class="kv"><span>Источник времени</span><b id="clockSrcName">—</b></div>
        <div class="kv"><span>Последняя синхронизация NTP</span><b id="clockLastNtp">—</b></div>
        <div class="kv"><span>RTC DS3231</span><b id="clockRtc">—</b></div>
        <div class="kv"><span>Смещение относительно UTC</span><b id="clockOffset">—</b></div>
        <div class="banner warn" id="clockWarn" hidden></div>
      </section>

      <section class="card span12">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-wifi"></use></svg>
            <span>Сеть Wi-Fi</span>
          </div>
        </div>
        <div class="netstatus" id="netStatus" data-state="idle">
          <span class="dot"></span><span id="netStatusText">состояние неизвестно</span>
        </div>
        <div class="kv"><span>IP / mDNS</span><b id="wifiNet">—</b></div>
        <div class="kv" id="apRow" hidden><span>Резервная точка</span><b id="apInfo">—</b></div>

        <div id="wifiCard" class="wifi-card-box" hidden>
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
              <input type="password" id="wifiPass" class="netinput" autocomplete="off" form="pwForm"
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
          <div class="btnrow" style="margin-top:0.75rem"><button id="btnWifiSave" class="btn primary">Сохранить и подключиться</button></div>
          <div class="row small" id="wifiSaveState">Настройки сети сохраняются в NVS. Устройство продолжит работать автономно, пока подключается.</div>
        </div>

        <div class="btnrow"><button id="btnChangeWifi" class="btn">Изменить сеть</button></div>
        <div class="row small" id="changeWifiState" hidden></div>
      </section>

      <section class="card span2" id="mqttCard">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-refresh"></use></svg>
            <span>MQTT / Home Assistant</span>
          </div>
        </div>
        <div class="netstatus" id="mqttStatus" data-state="idle">
          <span class="dot"></span><span id="mqttStatusText">выключено</span>
        </div>
        <div class="ctrl switch" style="padding:0.75rem 0;border-bottom:1px solid var(--line-light)">
          <div>
            <label for="mqttEnabled" style="font-weight:600;font-size:0.95rem">Включить MQTT</label>
            <div class="hint" style="margin-top:2px;font-size:0.8rem;color:var(--muted)">Интеграция с брокером и Home Assistant</div>
          </div>
          <input type="checkbox" id="mqttEnabled" class="toggle" role="switch">
        </div>
        <div class="btnrow">
          <button id="btnMqttDetails" class="btn sm" type="button"
                  aria-expanded="false" aria-controls="mqttDetails"
                  title="Показать или скрыть настройки брокера">Настройки брокера<span class="chev" aria-hidden="true">▸</span></button>
        </div>
        <div id="mqttDetails" hidden>
          <div class="ctrl">
            <label for="mqttHost">Брокер (адрес)</label>
            <div class="ctrl-row">
              <input type="text" id="mqttHost" class="netinput" autocomplete="off" placeholder="192.168.1.10">
              <input type="number" id="mqttPort" class="netinput" min="1" max="65535" placeholder="1883">
            </div>
          </div>
          <div class="ctrl">
            <label for="mqttUser">Пользователь</label>
            <input type="text" id="mqttUser" class="netinput" autocomplete="off"
                   placeholder="оставьте пустым, если не нужно">
          </div>
          <div class="ctrl">
            <label for="mqttPass">Пароль брокера</label>
            <div class="ctrl-row">
              <input type="password" id="mqttPass" class="netinput" autocomplete="off" form="pwForm"
                     placeholder="оставьте пустым, чтобы не менять">
              <button id="btnMqttShowPass" class="btn sm" type="button" aria-pressed="false">Показать</button>
            </div>
            <div class="row small" id="mqttPassHint"></div>
          </div>
          <div class="ctrl">
            <label for="mqttPrefix">Префикс discovery</label>
            <input type="text" id="mqttPrefix" class="netinput" autocomplete="off" placeholder="homeassistant">
          </div>
        </div>
        <div class="btnrow"><button id="btnMqttSave" class="btn primary">Сохранить</button></div>
        <div class="row small" id="mqttSaveState">MQTT выключен по умолчанию. Пароль
          не отдаётся браузеру: поле всегда пустое. Только локальный брокер, без TLS.</div>
      </section>

      <section class="card span6">
        <div class="card-header">
          <div class="card-title">
            <svg class="card-icon"><use href="#ic-download"></use></svg>
            <span>Обновление и сервис</span>
          </div>
        </div>
        <div class="btnrow">
          <button id="btnUpdate" class="btn" type="button">Обновить прошивку (OTA)</button>
          <button id="btnExport" class="btn">Скачать данные (JSON)</button>
        </div>
        <div class="row small">Выгрузка содержит настройки, датчики, историю циклов и счётчики
          износа Flash. При прошивке реле принудительно выключается; после установки устройство
          перезагрузится и вернётся к работе само.</div>
      </section>

      <section class="card danger span6">
        <div class="card-header">
          <div class="card-title" style="color: var(--bad);">
            <svg class="card-icon"><use href="#ic-alert"></use></svg>
            <span>Опасная зона</span>
          </div>
        </div>
        <div class="btnrow">
          <button id="btnReboot" class="btn warn">Перезагрузить ESP</button>
          <button id="btnFactory" class="btn bad">Заводские настройки</button>
        </div>
        <div class="row small">Reboot и factory reset выполняются ядром в следующем проходе цикла, а не обработчиком HTTP.</div>
      </section>
      </div>`;

    T.setText(q('uiVersion'), 'v' + T.UI_VERSION);

    q('btnScan').addEventListener('click', scanWifi);
    q('btnWifiSave').addEventListener('click', saveWifi);
    q('btnShowPass').addEventListener('click', togglePassVisibility);
    q('btnChangeWifi').addEventListener('click', changeWifi);
    q('btnMqttSave').addEventListener('click', saveMqtt);
    q('btnMqttShowPass').addEventListener('click', toggleMqttPass);
    q('btnMqttDetails').addEventListener('click', toggleMqttDetails);
    let mqttDetailsOpen = false;
    try { mqttDetailsOpen = localStorage.getItem(MQTT_DETAILS_KEY) === '1'; } catch (e) { }
    applyMqttDetails(mqttDetailsOpen);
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
    loadMqttForm();
    startMqttPoll();
  }

  async function reboot() {
    const ok = await T.askConfirm({
      title: 'Перезагрузить ESP?',
      text: 'Нагрев продолжится по логике прошивки сразу после загрузки; страница отстанет секунд на 20.',
      okText: 'Перезагрузить',
    });
    if (!ok) return;
    try { await T.post('/api/reboot'); T.toast('Перезагрузка…', 'warn'); }
    catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }
  async function factory() {
    const ok = await T.askConfirm({
      title: 'Заводские настройки?',
      text: 'Будут стёрты ВСЕ настройки, адреса датчиков и история циклов. Действие необратимо.',
      okText: 'Сбросить всё',
    });
    if (!ok) return;
    const sure = await T.askConfirm({
      title: 'Точно сбросить?',
      text: 'Восстановить настройки после сброса будет нельзя.',
      okText: 'Да, сбросить',
    });
    if (!sure) return;
    try { await T.post('/api/factory-reset'); T.toast('Сброс выполнен, ожидается перезагрузка…', 'warn'); }
    catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }

  function unmount() { stopWifiPoll(); stopMqttPoll(); root = null; }

  T.register('system', { mount, unmount, live });
})();
