'use strict';
// Страница «Датчики» (UI 3.x): оба DS18B20 подробно, карточки BLE и блок
// SENSOR BACKUP. Вердикт карточки DS строится на самых свежих полях: занятость
// канала (slot) приходит живым кадром (sl0/sl1), а ром-адрес — из 30-секундного
// снимка и может отставать, но на вердикт не влияет (BUG-043: не смешивать
// живое поле и поле снимка в одном выводе).
(function () {
  const T = window.TH;
  let root = null;
  let timer = null;
  const q = (id) => root && root.querySelector('#' + id);

  function paintSensor(idx, online, valid, raw, rom, fails, slot, absent, counts) {
    const box = q(`sensor${idx}Box`);
    if (!box) return;
    const freeChannel = slot === -1;
    const romKnown = rom !== undefined;
    const romOk = romKnown && !!rom && !freeChannel;

    box.classList.toggle('lost', !romOk || (!online && romOk));
    T.setText(q(`sensor${idx}Temp`), (valid ? Number(raw).toFixed(2) : '--.--') + ' °C');
    T.setText(q(`sensor${idx}Rom`), romOk ? T.esc(rom) : '—');

    const p = q(`sensor${idx}State`);
    if (!romKnown) { T.setText(p, 'нет связи'); p.className = 'pill'; }
    else if (freeChannel) { T.setText(p, 'Проверьте датчик'); p.className = 'pill warn'; }
    else if (!rom) { T.setText(p, 'нет адреса'); p.className = 'pill'; }
    else if (online && valid) { T.setText(p, 'OK'); p.className = 'pill ok'; }
    else if (absent > 0) { T.setText(p, `нет на шине, ждём (${absent})`); p.className = 'pill lost'; }
    else if (online) { T.setText(p, 'нет данных'); p.className = 'pill'; }
    else { T.setText(p, `ошибка (${fails || 0})`); p.className = 'pill lost'; }

    const slotEl = q(`sensor${idx}Slot`);
    if (slotEl) T.setText(slotEl, (slot === undefined) ? '—' : (freeChannel ? 'свободен' : String(slot + 1)));
    const failEl = q(`sensor${idx}Fails`);
    if (failEl) T.setText(failEl, (fails === undefined) ? '—' : String(fails));

    // «Подробно» карточки: те же поля снимка, что раньше показывала общая
    // таблица. CRC и обрывы — по каналу (crc0/loss0, crc1/loss1).
    const cnt = counts || {};
    const setD = (id, v) => { const el = q(`sensor${idx}${id}`); if (el) T.setText(el, v); };
    setD('RomD', romOk ? rom : '—');
    setD('SlotD', (slot === undefined) ? '—'
      : (freeChannel ? 'свободен — ждёт датчика' : String(slot + 1)));
    setD('AbsentD', absent !== undefined ? String(absent) : '—');
    setD('CrcD', cnt.crc !== undefined ? String(cnt.crc) : '—');
    setD('LossD', cnt.loss !== undefined ? String(cnt.loss) : '—');
    setD('FailsD', (fails === undefined) ? '—' : String(fails));
  }

  function live(s) {
    if (!root) return;
    const sen = s.sensors || {};
    // Счётчики по каналу приходят живым кадром (crc0/loss0/crc1/loss1) и
    // попадают в снимок через mergeLive; живые поля берутся из снимка, как
    // и остальные данные карточки (BUG-043: не смешивать источники).
    paintSensor(0, sen.online0, sen.valid0, sen.raw0, sen.rom0, sen.failures0, sen.slot0, sen.absentScans0,
      { crc: sen.crc0, loss: sen.loss0 });
    paintSensor(1, sen.online1, sen.valid1, sen.raw1, sen.rom1, sen.failures1, sen.slot1, sen.absentScans1,
      { crc: sen.crc1, loss: sen.loss1 });

    const avg = q('sensorsAvg');
    const bleActive = !!s.sourceActiveBle;
    T.setText(q('sensorsAvgLabel'), bleActive ? 'Регулятор (BLE)' : 'Средняя (регулятор)');
    if (avg) T.setText(avg, s.temperatureValid ? s.temperature.toFixed(2) + ' °C' : '--.-- °C');
    // [AUD-018] Прогрев фильтров: в первые секунды после загрузки (и после
    // восстановления) регулятор работает по СЫРОМУ значению. Раньше признак
    // был только в API, и в интерфейсе незаметно было, что температура
    // «прыгает» — владелец искал причину в датчике.
    const skipLine = q('skipFiltersLine');
    if (skipLine) skipLine.hidden = !s.skipFilters;
    const dsRow = q('sensorsDsRow');
    if (dsRow) {
      dsRow.hidden = !bleActive;
      if (bleActive) {
        const dsValid = !!(s.sensor0 || s.sensor1);
        T.setText(q('sensorsDsAvg'), dsValid && s.filteredTemperature !== undefined
          ? Number(s.filteredTemperature).toFixed(2) + ' °C' : '—');
      }
    }

    // [находка владельца 19.10.2026] Системные счётчики неисправностей жили
    // картой «Диагностика» на «Системе» и дублировали карточку датчика. Теперь
    // они здесь: строка видна ТОЛЬКО когда что-то случилось — «исправно» уже
    // говорят плашки OK. Поканальные счётчики — в «Подробно» карточки выше.
    // lossEvents — СОБЫТИЯ потери канала; readGlitches — одиночные неудачные
    // чтения, которые канал пережил; crcErrors — значения ВНЕ диапазона, а не
    // ошибки CRC шины (библиотека отдаёт -127 и при обрыве, и при CRC).
    const dg = (s.system && s.system.diagnostics) || {};
    const dgParts = [];
    if (dg.crcErrors) dgParts.push(`вне диапазона: ${dg.crcErrors}`);
    if (dg.lossEvents) dgParts.push(`обрыв: ${dg.lossEvents}`);
    if (dg.powerOnResets) dgParts.push(`перезапуск: ${dg.powerOnResets}`);
    if (dg.stuckTrips) dgParts.push(`залипаний: ${dg.stuckTrips}`);
    if (dg.stuckFalseAlarms) dgParts.push(`ложных тревог: ${dg.stuckFalseAlarms}`);
    if (dg.readGlitches) dgParts.push(`сбоев чтения: ${dg.readGlitches}`);
    const dgLine = q('sensorDiagLine');
    if (dgLine) {
      dgLine.hidden = dgParts.length === 0;
      if (dgParts.length) {
        T.setText(dgLine, 'Неисправности с перезагрузки — ' + dgParts.join(' · ')
          + '. Подробно — в карточке датчика.');
      }
    }

    const recSamples = s.recoverySamples !== undefined ? s.recoverySamples : sen.recoverySamples;
    const recLine = q('recoveryLine');
    if (recSamples !== undefined && recSamples > 0 && recSamples < 5) {
      recLine.hidden = false; T.setText(q('recoverySamples'), String(recSamples));
    } else if (recSamples >= 5 && (s.sensor0 || s.sensor1)) {
      recLine.hidden = false; T.setText(q('recoverySamples'), String(recSamples));
    } else recLine.hidden = true;

    const dv = q('sensorDivergence');
    if (dv) {
      const ch = s.outlierChannel;
      const excluded = ch === 0 || ch === 1;
      const has = s.divergenceSeconds > 0 || excluded;
      dv.hidden = !has;
      if (has) {
        T.setText(dv, ch === 0 ? 'датчик 1 отклонён'
          : (ch === 1 ? 'датчик 2 отклонён' : 'расхождение датчиков'));
        dv.className = 'pill warn';
      }
    }

    const backupOn = s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE';
    const card = q('backupCard');
    card.hidden = !backupOn;
    if (!backupOn) return;

    // Подпись плашки строится по РЕЖИМУ, а не по одному шаблону: «оба датчика
    // недоступны» неверно для залипших датчиков (они в сети, но показания
    // заморожены), а «управление по таймеру» — для SAFE MODE, где реле просто
    // выключено.
    const banner = q('backupBanner');
    if (banner) {
      T.setText(banner, s.mode === 'SAFE MODE'
        ? 'Датчиков нет, и надёжной истории циклов тоже. Реле выключено, управление отключено.'
        : 'Обратной связи нет: достоверных измерений нет — датчики недоступны или залипли. Реле управляется по таймеру фаз.');
    }

    const b = s.backup || {};
    T.setText(q('backupPhase'), b.phase || '—');
    if (b.suspended) {
      T.setText(q('backupElapsed'), 'нагрев приостановлен');
      T.setText(q('backupRemaining'), 'регулирование выключено');
      T.setText(q('backupDuration'), '');
    } else {
      T.setText(q('backupElapsed'), 'прошло ' + (b.phaseElapsed || '00:00:00'));
      T.setText(q('backupRemaining'), b.phaseRemaining || '—');
      T.setText(q('backupDuration'), 'из ' + (b.phaseDuration || '00:00:00'));
    }

    const reasonEl = q('backupReason');
    if (b.coldStart) {
      T.setText(reasonEl, 'Длительности фаз фиксированные: 30 мин нагрев, 30 мин остывание. '
        + 'История циклов не использовалась — после загрузки не было ни одного измерения.');
    } else if (b.lastTempValid) {
      // bl из живого кадра — в МИНУТАХ (в резерве растёт сутками), а
      // lastTempAgeSeconds из снимка — в секундах. Единицы разные осознанно.
      const age = b.lastTempAgeMinutes !== undefined ? T.fmtDur(b.lastTempAgeMinutes * 60) : T.fmtDur(b.lastTempAgeSeconds);
      T.setText(reasonEl, `Обратной связи нет. Последнее измерение ${b.lastTemperature !== undefined ? b.lastTemperature.toFixed(2) : '—'} °C `
        + `было ${age} назад; фазы идут по взвешенной оценке длительностей циклов из истории.`);
    } else {
      T.setText(reasonEl, 'Обратной связи нет: ни одного достоверного измерения с загрузки. '
        + 'Длительности фаз фиксированные.');
    }

    // «Расписание фаз» — это то, чем РЕАЛЬНО управляется реле: длительности с
    // потолком [BUG-008] (scheduleHeatingSeconds/scheduleCoolingSeconds с
    // устройства). Сырая оценка показывается рядом, только когда потолок её
    // срезал, — иначе строка «Расписание фаз» противоречила бы полю «из …» выше.
    //
    // Счётчики циклов и веса живут в T.state.cyc и заполняются ТОЛЬКО страницей
    // «История» (data32/history.js по /api/history). На свежей странице датчиков
    // их ещё нет, и «по 0 циклам, веса —» было бы прямой ложью о том, из чего
    // взято расписание. Поэтому суффикс со счётчиками добавляется, только когда
    // они действительно известны; иначе — честная общая формулировка.
    if (s.mode === 'SAFE MODE') {
      // В SAFE MODE фазы не используются вовсе: истории циклов нет, реле
      // выключено. Строка о расписании была бы утверждением о несуществующем.
      T.setText(q('backupCycles'), '');
      return;
    }
    const cyc = T.state.cyc || {};
    const byCycles = cyc.heating
      ? ` — взвешенная оценка по ${cyc.heating} циклам нагрева / ${cyc.cooling} остывания, веса ${cyc.weights}`
      : ' — взвешенная оценка по истории завершённых циклов';
    const schedH = b.scheduleHeatingSeconds !== undefined
      ? T.fmtDur(b.scheduleHeatingSeconds) : (b.estimatedHeating || '—');
    const schedC = b.scheduleCoolingSeconds !== undefined
      ? T.fmtDur(b.scheduleCoolingSeconds) : (b.estimatedCooling || '—');
    const cappedNote = (b.estimatedHeating && b.estimatedHeating !== schedH)
      ? ` (оценка истории ${b.estimatedHeating} / ${b.estimatedCooling} ограничена потолком)`
      : '';
    T.setText(q('backupCycles'),
      `Расписание фаз: нагрев ${schedH} · остывание ${schedC}${cappedNote}${byCycles}`);
  }

  // --- BLE-датчики LYWSD03MMC (только ESP32/C3) ---
  // ESP8266 отдаёт /api/ble {"supported":false}, и карточка просто скрыта.
  // Опрос отдельный от WS: список и имена меняются редко, а живой кадр
  // по-прежнему несёт только sa/sb/sr/sl. DOM карточек перестраивается
  // только при смене набора MAC, остальные поля обновляются точечно.
  let bleTimer = null;
  let blePolling = false;
  let blePollAgain = false;
  let blePollGen = 0;
  let bleAvailable = true;
  let bleBusy = false;
  let bleMacs = null;
  let renameDialog = null;
  const bleRows = new Map();

  function fmtBleTemp(v) {
    return (v === undefined || v === null) ? '—' : (Number(v) / 100).toFixed(2) + ' °C';
  }
  function fmtBleHum(v) {
    return (v === undefined || v === null) ? '—' : (Number(v) / 100).toFixed(1) + ' %';
  }
  function fmtBleBatt(v) {
    return (v === undefined || v === null || Number(v) < 0) ? '—' : Number(v) + ' %';
  }
  function fmtBleMv(v) {
    return !v ? '—' : (Number(v) / 1000).toFixed(3) + ' В';
  }
  function fmtBleRssi(v) {
    return (v === undefined || v === null) ? '—' : Number(v) + ' дБм';
  }
  function fmtBleAge(sec) {
    if (sec === undefined || sec === null) return '—';
    const s = Math.max(0, Math.floor(Number(sec) || 0));
    if (s < 5) return 'только что';
    if (s < 60) return s + ' с назад';
    if (s < 3600) return Math.floor(s / 60) + ' мин назад';
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    return m ? h + ' ч ' + m + ' мин назад' : h + ' ч назад';
  }
  function bleStateText(st) {
    return st === 'live' ? 'доступен'
      : st === 'restoring' ? 'восстановление'
      : st === 'stale' ? 'нет связи' : 'нет данных';
  }
  function bleStateClass(st) {
    return st === 'live' ? 'pill ok'
      : st === 'restoring' ? 'pill warn'
      : st === 'stale' ? 'pill lost' : 'pill';
  }

  function bleEmptyHtml(title, note) {
    return `<div class="ble-empty"><b>${T.esc(title)}</b><span>${T.esc(note)}</span></div>`;
  }

  function rebuildBleRows(d) {
    const box = q('bleDevices');
    if (!box) return;
    const devs = d.devices || [];
    const macs = devs.map((x) => x.mac).join(',');
    if (macs === bleMacs) return;
    bleMacs = macs;
    bleRows.clear();
    if (!devs.length) {
      box.innerHTML = bleAvailable
        ? bleEmptyHtml('Рядом нет датчиков LYWSD03MMC',
          'Нужен датчик с прошивкой ATC (pvvx/atc1441) и включённым BLE.')
        : bleEmptyHtml('BLE недоступен',
          'Стек BLE не инициализирован; источник остаётся DS18B20.');
      return;
    }
    box.innerHTML = devs.map((x) => `
      <article class="sensor ble-card" data-mac="${T.esc(x.mac)}">
        <div class="ble-head">
          <div class="ble-id">
            <div class="ble-name"></div>
            <div class="ble-type">LYWSD03MMC</div>
          </div>
          <span class="pill ble-state">—</span>
        </div>
        <div class="ble-temp">—</div>
        <div class="ble-last" hidden></div>
        <div class="ble-metrics">
          <span class="ble-metric"><span class="ble-metric-k">Влажность</span><b class="ble-h">—</b></span>
          <span class="ble-metric"><span class="ble-metric-k">Батарея</span><b class="ble-b">—</b></span>
        </div>
        <div class="ble-mac"></div>
        <div class="ble-updated"></div>
        <div class="ble-actions">
          <button class="btn ble-select" type="button">Выбрать источником</button>
          <div class="ble-current" hidden><span class="dot"></span><span class="ble-current-text"></span></div>
          <button class="btn ghost ble-rename" type="button">Изменить имя</button>
        </div>
        <details class="ble-details">
          <summary>Подробно</summary>
          <div class="ble-detail-row"><span>MAC-адрес</span><b class="ble-d-mac"></b></div>
          <div class="ble-detail-row"><span>RSSI</span><b class="ble-d-rssi"></b></div>
          <div class="ble-detail-row"><span>Формат рекламы</span><b class="ble-d-fmt"></b></div>
          <div class="ble-detail-row"><span>Напряжение</span><b class="ble-d-mv"></b></div>
          <div class="ble-detail-row"><span>Последний пакет</span><b class="ble-d-age"></b></div>
          <div class="ble-detail-row ble-d-lastrow" hidden><span>Последние данные</span><b class="ble-d-last"></b></div>
        </details>
      </article>`).join('');
    box.querySelectorAll('.ble-card[data-mac]').forEach((el) => {
      const mac = el.dataset.mac;
      const rec = {
        el,
        device: null,
        name: el.querySelector('.ble-name'),
        state: el.querySelector('.ble-state'),
        temp: el.querySelector('.ble-temp'),
        last: el.querySelector('.ble-last'),
        h: el.querySelector('.ble-h'),
        b: el.querySelector('.ble-b'),
        mac: el.querySelector('.ble-mac'),
        updated: el.querySelector('.ble-updated'),
        select: el.querySelector('.ble-select'),
        current: el.querySelector('.ble-current'),
        currentText: el.querySelector('.ble-current-text'),
        rename: el.querySelector('.ble-rename'),
        dMac: el.querySelector('.ble-d-mac'),
        dRssi: el.querySelector('.ble-d-rssi'),
        dFmt: el.querySelector('.ble-d-fmt'),
        dMv: el.querySelector('.ble-d-mv'),
        dAge: el.querySelector('.ble-d-age'),
        dLastRow: el.querySelector('.ble-d-lastrow'),
        dLast: el.querySelector('.ble-d-last'),
      };
      bleRows.set(mac, rec);
      rec.select.addEventListener('click', () => chooseBleSource(mac));
      rec.rename.addEventListener('click', () => {
        const x = rec.device || {};
        openBleNameDialog(mac, x.name || rec.name.textContent, rec.rename);
      });
    });
  }

  function updateBleCard(rec, x, d) {
    rec.device = x;
    const live = x.state === 'live';
    const act = !!x.act;
    const pref = !!x.pref && !act;
    const name = x.name || x.mac;

    T.setText(rec.name, name);
    T.setText(rec.state, bleStateText(x.state));
    rec.state.className = bleStateClass(x.state) + ' ble-state';

    T.setText(rec.temp, live ? fmtBleTemp(x.t) : '—');
    rec.temp.classList.toggle('muted', !live);

    const showLast = !live && !!x.hasValue;
    rec.last.hidden = !showLast;
    if (showLast) T.setText(rec.last, 'Последнее значение: ' + fmtBleTemp(x.t));

    T.setText(rec.h, live ? fmtBleHum(x.h) : '—');
    T.setText(rec.b, live ? fmtBleBatt(x.b) : '—');
    rec.b.classList.toggle('bad', live && typeof x.b === 'number' && x.b >= 0 && x.b < 20);

    T.setText(rec.mac, x.mac);
    T.setText(rec.dMac, x.mac);
    T.setText(rec.dRssi, fmtBleRssi(x.rssi));
    T.setText(rec.dFmt, x.fmt === 'atc' ? 'ATC' : (x.fmt === 'custom' ? 'Custom' : '—'));
    T.setText(rec.dMv, fmtBleMv(x.mv));
    T.setText(rec.dAge, fmtBleAge(x.ageS));
    rec.dLastRow.hidden = !showLast;
    T.setText(rec.dLast, showLast
      ? fmtBleTemp(x.t) + ' · ' + fmtBleHum(x.h) + ' · ' + fmtBleBatt(x.b) : '');

    if (live) {
      T.setText(rec.updated, 'Обновлено ' + fmtBleAge(x.ageS));
    } else if (x.state === 'restoring') {
      T.setText(rec.updated, 'Ожидает восстановления · ' + fmtBleAge(x.ageS));
    } else if (x.state === 'stale') {
      T.setText(rec.updated, 'Нет связи · последний пакет ' + fmtBleAge(x.ageS));
    } else {
      T.setText(rec.updated, 'Измерений ещё нет · пакет ' + fmtBleAge(x.ageS));
    }

    rec.el.classList.toggle('is-active', act);
    rec.el.classList.toggle('is-pref', pref);
    rec.el.classList.toggle('is-lost', !live);

    const waiting = pref && (!live || x.state === 'restoring'
      || (d.active && d.active.kind === 'ds18b20'));
    // «Нет связи» безопасно выбрать нельзя: регулятору нужен актуальный BLE.
    // Кнопка остаётся на месте, но disabled — карточка не меняет состав.
    const canSelect = x.state === 'live';
    rec.select.hidden = act || pref;
    rec.current.hidden = !(act || pref);
    if (act || pref) {
      rec.current.classList.toggle('is-pref', pref);
      const dot = rec.current.querySelector('.dot');
      if (dot) dot.className = 'dot ' + (act ? 'on' : 'hb');
      T.setText(rec.currentText, act
        ? 'Используется регулятором'
        : (waiting ? 'Выбран · ожидает восстановления' : 'Выбран'));
    } else if (!canSelect && !rec.select.hidden) {
      rec.select.title = 'Нет связи — выбрать источником нельзя';
    } else {
      rec.select.title = '';
    }
    rec.select.disabled = bleBusy || !bleAvailable || !canSelect;
    rec.select.setAttribute('aria-label', 'Выбрать источником: ' + name);
    rec.rename.setAttribute('aria-label', 'Изменить имя датчика ' + name);
  }

  function updateBleSummary(d) {
    const devs = d.devices || [];
    T.setText(q('bleCount'), 'Обнаружено: ' + devs.length);

    const act = d.active || {};
    const pref = d.preferred || {};
    const actDev = act.kind === 'ble' ? devs.find((x) => x.mac === act.mac) : null;
    const prefDev = pref.kind === 'ble' ? devs.find((x) => x.mac === pref.mac) : null;

    let text;
    let dot = '';
    if (act.kind === 'ble') {
      text = 'Регулятор: ' + (actDev ? actDev.name : (act.mac || 'BLE')) + ' · BLE';
      dot = 'on';
    } else if (act.kind === 'ds18b20') {
      text = 'Регулятор: DS18B20';
      if (pref.kind === 'ble') {
        text += act.reason === 'ble_restoring'
          ? ' · BLE восстанавливается' : ' · BLE недоступен';
        dot = 'hb';
      }
    } else {
      text = 'Регулятор: нет источника';
      if (pref.kind === 'ble') text += ' · BLE недоступен';
    }
    if (pref.kind === 'ble' && !prefDev) {
      text += ' · ' + (pref.mac || 'датчик') + ' не обнаружен';
      dot = 'hb';
    }

    T.setText(q('bleSourceText'), text);
    const dotEl = q('bleSourceDot');
    if (dotEl) dotEl.className = 'dot' + (dot ? ' ' + dot : '');
    const dsBtn = q('bleDsBtn');
    if (dsBtn) dsBtn.hidden = pref.kind !== 'ble';
  }

  function applyBleBusy() {
    bleRows.forEach((r) => {
      const can = !!(r.device && !r.device.act && !r.device.pref
        && r.device.state === 'live');
      r.select.disabled = bleBusy || !bleAvailable || !can;
    });
    const ds = q('bleDsBtn');
    if (ds) ds.disabled = bleBusy;
  }

  async function chooseBleSource(mac) {
    if (bleBusy) return;
    const r = bleRows.get(mac);
    if (r && r.device && r.device.state !== 'live') return;
    const name = (r && r.device && r.device.name) || mac;
    bleBusy = true;
    applyBleBusy();
    try {
      await T.putJSON('/api/ble/source', { source: 'ble', mac });
      T.toast('Источник: ' + name, 'ok');
      setTimeout(pollBle, 400);
    } catch (e) {
      // [AUD-007, ревью] Устройство отвечает 409 «names table is full», если
      // таблица имён заполнена: выбрать новый датчик тогда нельзя (удалить
      // запись из таблицы API не умеет). Раньше отказ наступал уже после
      // ответа «ok», и интерфейс показывал «Источник: <имя>», хотя источник
      // не переключился.
      const why = /names table is full/.test(String(e && e.message))
        ? 'таблица имён заполнена (максимум 6) — выберите уже известный датчик'
        : (e && e.message);
      T.toast('Не удалось выбрать источник: ' + why, 'error');
    } finally {
      bleBusy = false;
      applyBleBusy();
    }
  }

  async function chooseDsSource() {
    if (bleBusy) return;
    bleBusy = true;
    applyBleBusy();
    try {
      await T.putJSON('/api/ble/source', { source: 'ds18b20' });
      T.toast('Источник: DS18B20', 'ok');
      setTimeout(pollBle, 400);
    } catch (e) {
      T.toast('Не удалось вернуть DS18B20: ' + e.message, 'error');
    } finally {
      bleBusy = false;
      applyBleBusy();
    }
  }

  function openBleNameDialog(mac, currentName, trigger) {
    if (renameDialog) return;
    const back = document.createElement('div');
    back.className = 'modal-back';
    const box = document.createElement('div');
    box.className = 'modal';
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-modal', 'true');
    box.setAttribute('aria-label', 'Имя BLE-датчика');

    const h = document.createElement('h3');
    h.textContent = 'Имя датчика';
    const hint = document.createElement('p');
    hint.className = 'modal-hint';
    hint.textContent = 'MAC ' + mac + '. Имя хранится на устройстве и привязано к этому адресу.';

    const form = document.createElement('form');
    form.className = 'ble-form';
    form.noValidate = true;
    const label = document.createElement('label');
    label.className = 'label';
    label.setAttribute('for', 'bleNameInput');
    label.textContent = 'Имя';
    const input = document.createElement('input');
    input.type = 'text';
    input.id = 'bleNameInput';
    input.maxLength = 24;
    input.value = currentName;
    input.autocomplete = 'off';
    input.setAttribute('enterkeyhint', 'done');
    const err = document.createElement('div');
    err.className = 'ble-form-error';
    err.setAttribute('role', 'alert');
    const row = document.createElement('div');
    row.className = 'row';
    const save = document.createElement('button');
    save.className = 'btn primary';
    save.type = 'submit';
    save.textContent = 'Сохранить';
    const cancel = document.createElement('button');
    cancel.className = 'btn ghost';
    cancel.type = 'button';
    cancel.textContent = 'Отмена';
    row.append(save, cancel);
    form.append(label, input, err, row);
    box.append(h, hint, form);
    back.append(box);
    document.body.appendChild(back);

    let saving = false;
    const close = () => {
      document.removeEventListener('keydown', onKey);
      back.remove();
      renameDialog = null;
      if (trigger && trigger.focus) {
        try { trigger.focus(); } catch (e) { }
      }
    };
    const onKey = (ev) => {
      if (ev.key !== 'Escape' || saving) return;
      ev.preventDefault();
      close();
    };
    document.addEventListener('keydown', onKey);
    back.addEventListener('click', (ev) => {
      if (ev.target === back && !saving) close();
    });
    cancel.addEventListener('click', () => { if (!saving) close(); });
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (saving) return;
      const name = input.value.trim();
      if (!name) {
        err.textContent = 'Имя не может быть пустым';
        err.classList.add('bad');
        input.focus();
        return;
      }
      saving = true;
      save.disabled = true;
      cancel.disabled = true;
      input.readOnly = true;
      err.classList.remove('bad');
      err.textContent = 'Сохранение…';
      try {
        await T.putJSON('/api/ble/name', { mac, name });
        T.toast('Имя сохранено', 'ok');
        close();
        setTimeout(pollBle, 200);
      } catch (e) {
        err.textContent = 'Не удалось сохранить имя: ' + e.message;
        err.classList.add('bad');
        saving = false;
        save.disabled = false;
        cancel.disabled = false;
        input.readOnly = false;
        input.focus();
      }
    });

    renameDialog = { back, close };
    input.focus();
    input.select();
  }

  async function pollBle() {
    if (!root) return;
    if (blePolling) { blePollAgain = true; return; }
    blePolling = true;
    const gen = blePollGen;
    const myRoot = root;
    try {
      const d = await T.getJSON('/api/ble');
      if (gen !== blePollGen || root !== myRoot) return;
      const card = q('bleCard');
      if (!card) return;
      card.hidden = !d.supported;
      if (!d.supported) return;
      bleAvailable = d.bleAvailable !== false;

      const hint = q('bleHint');
      if (hint) {
        hint.hidden = bleAvailable || !(d.devices || []).length;
        if (!bleAvailable) {
          T.setText(hint, 'BLE-стек не инициализирован: источник остаётся DS18B20.');
        }
      }
      rebuildBleRows(d);
      (d.devices || []).forEach((x) => {
        const r = bleRows.get(x.mac);
        if (r) updateBleCard(r, x, d);
      });
      updateBleSummary(d);
      const dropped = Number(d.dropped) || 0;
      const dropRow = q('bleDropped');
      if (dropRow) {
        dropRow.hidden = dropped <= 0;
        if (dropped > 0) T.setText(q('bleDroppedCount'), dropped);
      }
      applyBleBusy();
    } catch (e) {
      // Карточка не критична для управления: сетевую ошибку не показываем,
      // следующий опрос через 5 с сам всё поправит.
    } finally {
      if (gen === blePollGen) {
        blePolling = false;
        if (blePollAgain && root) {
          blePollAgain = false;
          setTimeout(pollBle, 0);
        }
      }
    }
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <div class="grid">
        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('sensors')}<span>Датчики температуры DS18B20</span></h2>
          </div>
          <div class="sensor-grid" style="display:grid;grid-template-columns: repeat(auto-fit, minmax(280px, 1fr)); gap: 1rem; align-items: start;">
            <div class="sensor" id="sensor0Box" style="background:var(--surface-hover);padding:1.15rem;border-radius:var(--radius-sm);border:1px solid var(--line);display:flex;flex-direction:column;gap:0.5rem">
              <div style="display:flex;justify-content:space-between;align-items:center">
                <div class="sname" style="font-weight:700;font-size:1.05rem">Датчик 1</div>
                <span class="pill" id="sensor0State">unknown</span>
              </div>
              <div class="sval tabular" id="sensor0Temp" style="font-size:2rem;font-weight:700;color:var(--fg);margin:0.25rem 0">--.-- °C</div>
              <div class="srom tabular" id="sensor0Rom" style="font-family:var(--font-mono);font-size:0.8rem;color:var(--faint)">—</div>
              <details class="ble-details" style="margin-top:0.5rem">
                <summary style="cursor:pointer;color:var(--cold);font-weight:600;font-size:0.82rem">Подробно</summary>
                <div class="ble-detail-row"><span>Ром-адрес</span><b id="sensor0RomD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Канал</span><b id="sensor0SlotD">—</b></div>
                <div class="ble-detail-row"><span>Отсутствует, ресканов</span><b id="sensor0AbsentD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Ошибок чтения</span><b id="sensor0FailsD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Значение вне диапазона</span><b id="sensor0CrcD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Обрыв</span><b id="sensor0LossD" class="tabular">—</b></div>
              </details>
            </div>
            <div class="sensor" id="sensor1Box" style="background:var(--surface-hover);padding:1.15rem;border-radius:var(--radius-sm);border:1px solid var(--line);display:flex;flex-direction:column;gap:0.5rem">
              <div style="display:flex;justify-content:space-between;align-items:center">
                <div class="sname" style="font-weight:700;font-size:1.05rem">Датчик 2</div>
                <span class="pill" id="sensor1State">unknown</span>
              </div>
              <div class="sval tabular" id="sensor1Temp" style="font-size:2rem;font-weight:700;color:var(--fg);margin:0.25rem 0">--.-- °C</div>
              <div class="srom tabular" id="sensor1Rom" style="font-family:var(--font-mono);font-size:0.8rem;color:var(--faint)">—</div>
              <details class="ble-details" style="margin-top:0.5rem">
                <summary style="cursor:pointer;color:var(--cold);font-weight:600;font-size:0.82rem">Подробно</summary>
                <div class="ble-detail-row"><span>Ром-адрес</span><b id="sensor1RomD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Канал</span><b id="sensor1SlotD">—</b></div>
                <div class="ble-detail-row"><span>Отсутствует, ресканов</span><b id="sensor1AbsentD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Ошибок чтения</span><b id="sensor1FailsD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Значение вне диапазона</span><b id="sensor1CrcD" class="tabular">—</b></div>
                <div class="ble-detail-row"><span>Обрыв</span><b id="sensor1LossD" class="tabular">—</b></div>
              </details>
            </div>
          </div>
          <div class="row small" id="sensorDiagLine" hidden style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.5rem"></div>
          <div class="row small" id="recoveryLine" hidden style="padding:0.65rem 0.85rem;background:var(--warn-soft);border-radius:var(--radius-xs);color:var(--warn);margin-top:0.5rem">
            Восстановление: <b id="recoverySamples" class="tabular">0</b> / 5 валидных измерений
          </div>
          <div class="row small" id="skipFiltersLine" hidden style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.5rem">
            Фильтры прогреваются: показывается сырое значение датчика
          </div>
          <div class="row" style="margin-top:0.5rem"><span class="pill warn" id="sensorDivergence" hidden></span></div>
          <div class="stat-row" style="background:var(--surface-hover);padding:0.75rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line);margin-top:0.75rem">
            <span class="k" id="sensorsAvgLabel" style="font-weight:600">Средняя (регулятор)</span>
            <span class="v tabular" id="sensorsAvg" style="font-weight:700;font-size:1.15rem;color:var(--fg)">—</span>
          </div>
          <div class="stat-row" id="sensorsDsRow" hidden style="background:var(--surface-hover);padding:0.65rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line);margin-top:0.35rem">
            <span class="k">Среднее DS18B20</span>
            <span class="v tabular" id="sensorsDsAvg" style="font-weight:600">—</span>
          </div>
        </section>

        <section class="card span2" id="bleCard" hidden>
          <div class="card-header">
            <h2 class="card-title">${T.icon('bluetooth')}<span>Беспроводные датчики BLE (LYWSD03MMC)</span></h2>
            <span class="pill" id="bleCount">—</span>
          </div>
          <div class="ble-summary" style="display:flex;align-items:center;justify-content:space-between;padding:0.75rem 1rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line);flex-wrap:wrap;gap:0.75rem">
            <div class="ble-source" style="display:flex;align-items:center;gap:0.5rem">
              <span class="dot" id="bleSourceDot"></span>
              <span id="bleSourceText" style="font-weight:600;font-size:0.92rem">Регулятор: —</span>
            </div>
            <button class="btn ghost sm" id="bleDsBtn" type="button" hidden>Вернуться на DS18B20</button>
          </div>
          <div class="row small" id="bleHint" hidden></div>
          <div class="ble-grid" id="bleDevices" style="display:grid;grid-template-columns:repeat(auto-fill, minmax(280px, 1fr));gap:1rem;margin-top:0.75rem;align-items:start">
            <div class="ble-empty"><b>Сканирование…</b><span>Ищем датчики с прошивкой ATC.</span></div>
          </div>
          <div class="row small" id="bleDropped" hidden style="color:var(--faint);margin-top:0.5rem">Пропущено пакетов BLE: <b id="bleDroppedCount">0</b></div>
          <div class="row small" style="color:var(--faint);line-height:1.4;margin-top:0.5rem">Датчик должен быть прошит ATC (pvvx/atc1441), рекламировать UUID 0x181A и не использовать LE Long Range. Имена хранятся на устройстве.</div>
        </section>

        <section class="card backup span2" id="backupCard" hidden>
          <div class="card-header">
            <h2 class="card-title" style="color:var(--warn)">${T.icon('alert')}<span>Аварийный режим управления (Sensor backup)</span></h2>
          </div>
          <div class="banner warn" style="margin:0.25rem 0 0.75rem" id="backupBanner"></div>
          <div class="grid" style="grid-template-columns:repeat(auto-fit, minmax(200px, 1fr));gap:1rem">
            <div style="background:var(--surface-hover);padding:0.85rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line)">
              <div class="label" style="font-size:0.75rem;color:var(--muted);text-transform:uppercase;font-weight:700">Текущая фаза</div>
              <div class="value tabular" id="backupPhase" style="font-size:1.35rem;font-weight:700;color:var(--fg);margin:0.25rem 0">—</div>
              <div class="sub tabular" id="backupElapsed" style="font-size:0.82rem;color:var(--muted)">прошло 00:00:00</div>
            </div>
            <div style="background:var(--surface-hover);padding:0.85rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line)">
              <div class="label" style="font-size:0.75rem;color:var(--muted);text-transform:uppercase;font-weight:700">Осталось в фазе</div>
              <div class="value tabular" id="backupRemaining" style="font-size:1.35rem;font-weight:700;color:var(--warn);margin:0.25rem 0">—</div>
              <div class="sub tabular" id="backupDuration" style="font-size:0.82rem;color:var(--muted)">из 00:00:00</div>
            </div>
          </div>
          <div class="row small" id="backupReason" style="margin-top:0.75rem;color:var(--muted);line-height:1.45">—</div>
          <div class="row small" id="backupCycles" style="color:var(--faint);line-height:1.45;margin-top:0.25rem"></div>
        </section>
      </div>`;

    if (T.state.last) live(T.state.last);
    timer = setInterval(() => { if (T.state.last) live(T.state.last); }, 10000);

    const dsBtn = q('bleDsBtn');
    if (dsBtn) dsBtn.addEventListener('click', chooseDsSource);
    blePollGen++;
    bleMacs = null;
    bleRows.clear();
    bleBusy = false;
    blePolling = false;
    blePollAgain = false;
    bleAvailable = true;
    pollBle();
    bleTimer = setInterval(pollBle, 5000);
  }

  function unmount() {
    clearInterval(timer); timer = null;
    clearInterval(bleTimer); bleTimer = null;
    if (renameDialog) renameDialog.close();
    blePollGen++;
    bleMacs = null;
    bleRows.clear();
    bleBusy = false;
    blePolling = false;
    blePollAgain = false;
    bleAvailable = true;
    root = null;
  }

  T.register('sensors', { mount, unmount, live });
})();
