'use strict';
// Страница «Датчики» (UI 3.x): оба DS18B20 подробно и блок SENSOR BACKUP.
// Вердикт карточки строится на самых свежих полях: занятость канала (slot)
// приходит живым кадром (sl0/sl1), а ром-адрес — из 30-секундного снимка и
// может отставать, но на вердикт не влияет (BUG-043: не смешивать живое поле
// и поле снимка в одном выводе).
(function () {
  const T = window.TH;
  let root = null;
  let timer = null;
  const q = (id) => root && root.querySelector('#' + id);

  function paintSensor(idx, online, valid, raw, rom, fails, slot, absent) {
    const box = q(`sensor${idx}Box`);
    if (!box) return;
    const freeChannel = slot === -1;
    const romKnown = rom !== undefined;
    const romOk = romKnown && !!rom && !freeChannel;

    box.classList.toggle('lost', !romOk || (!online && romOk));
    T.setText(q(`sensor${idx}Temp`), (valid ? Number(raw).toFixed(2) : '--.--') + ' °C');
    T.setText(q(`sensor${idx}Rom`), romOk ? T.esc(rom) : '—');

    const romX = q(`sensor${idx}RomX`);
    if (romX) romX.textContent = romOk ? T.esc(rom) : '—';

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
  }

  function live(s) {
    if (!root) return;
    const sen = s.sensors || {};
    paintSensor(0, sen.online0, sen.valid0, sen.raw0, sen.rom0, sen.failures0, sen.slot0, sen.absentScans0);
    paintSensor(1, sen.online1, sen.valid1, sen.raw1, sen.rom1, sen.failures1, sen.slot1, sen.absentScans1);

    const avg = q('sensorsAvg');
    if (avg) T.setText(avg, s.temperatureValid ? s.temperature.toFixed(2) + ' °C' : '--.-- °C');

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

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Датчики DS18B20</h2>
        <div class="grid2">
          <div class="sensor" id="sensor0Box">
            <div class="sname">Датчик 1</div>
            <div class="sval" id="sensor0Temp">--.-- °C</div>
            <div class="srom" id="sensor0Rom">—</div>
            <span class="pill" id="sensor0State">unknown</span>
          </div>
          <div class="sensor" id="sensor1Box">
            <div class="sname">Датчик 2</div>
            <div class="sval" id="sensor1Temp">--.-- °C</div>
            <div class="srom" id="sensor1Rom">—</div>
            <span class="pill" id="sensor1State">unknown</span>
          </div>
        </div>
        <div class="row small" id="recoveryLine" hidden>
          Восстановление: <b id="recoverySamples">0</b> / 5 валидных измерений
        </div>
        <div class="row"><span class="pill warn" id="sensorDivergence" hidden></span></div>
        <div class="stat-row"><span class="k">Средняя (регулятор)</span><span class="v" id="sensorsAvg">—</span></div>
      </section>

      <section class="card span2">
        <h2>Подробно</h2>
        <div class="tbl-wrap"><table class="tbl">
          <thead><tr><th>Датчик</th><th>Канал</th><th>Ром-адрес</th><th class="ta-r">Ошибок</th></tr></thead>
          <tbody>
            <tr><td>Датчик 1</td><td id="sensor0Slot">—</td><td id="sensor0RomX">—</td><td class="ta-r" id="sensor0Fails">—</td></tr>
            <tr><td>Датчик 2</td><td id="sensor1Slot">—</td><td id="sensor1RomX">—</td><td class="ta-r" id="sensor1Fails">—</td></tr>
          </tbody>
        </table></div>
      </section>

      <section class="card backup span2" id="backupCard" hidden>
        <h2>Sensor backup</h2>
        <div class="banner warn" style="margin:0 0 12px" id="backupBanner"></div>
        <div class="grid2">
          <div>
            <div class="label">Текущая фаза</div>
            <div class="value sm" id="backupPhase">—</div>
            <div class="sub" id="backupElapsed">прошло 00:00:00</div>
          </div>
          <div>
            <div class="label">Осталось</div>
            <div class="value sm" id="backupRemaining">—</div>
            <div class="sub" id="backupDuration">из 00:00:00</div>
          </div>
        </div>
        <div class="row small" id="backupReason">—</div>
        <div class="row small" id="backupCycles"></div>
      </section>`;

    if (T.state.last) live(T.state.last);
    timer = setInterval(() => { if (T.state.last) live(T.state.last); }, 10000);
  }

  function unmount() { clearInterval(timer); timer = null; root = null; }

  T.register('sensors', { mount, unmount, live });
})();
