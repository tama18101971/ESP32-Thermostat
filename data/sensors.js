'use strict';
// Страница «Датчики»: оба датчика подробно и заметный блок SENSOR BACKUP.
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
    q(`sensor${idx}Temp`).textContent = (valid ? Number(raw).toFixed(2) : '--.--') + ' °C';
    q(`sensor${idx}Rom`).textContent = romOk ? T.esc(rom) : '—';

    const romX = q(`sensor${idx}RomX`);
    if (romX) romX.textContent = romOk ? T.esc(rom) : '—';

    const p = q(`sensor${idx}State`);
    if (!romKnown) { p.textContent = 'нет связи'; p.className = 'pill'; }
    else if (freeChannel) { p.textContent = 'канал свободен — вставьте датчик'; p.className = 'pill warn'; }
    else if (!rom) { p.textContent = 'нет адреса'; p.className = 'pill'; }
    else if (online && valid) { p.textContent = 'OK'; p.className = 'pill ok'; }
    else if (absent > 0) { p.textContent = `нет на шине, ждём (${absent})`; p.className = 'pill lost'; }
    else if (online) { p.textContent = 'нет данных'; p.className = 'pill'; }
    else { p.textContent = `ошибка (${fails || 0})`; p.className = 'pill lost'; }

    const slotEl = q(`sensor${idx}Slot`);
    if (slotEl) slotEl.textContent = (slot === undefined) ? '—' : (freeChannel ? 'свободен' : String(slot + 1));
    const failEl = q(`sensor${idx}Fails`);
    if (failEl) failEl.textContent = (fails === undefined) ? '—' : String(fails);
  }

  function live(s) {
    if (!root) return;
    const sen = s.sensors || {};
    paintSensor(0, sen.online0, sen.valid0, sen.raw0, sen.rom0, sen.failures0, sen.slot0, sen.absentScans0);
    paintSensor(1, sen.online1, sen.valid1, sen.raw1, sen.rom1, sen.failures1, sen.slot1, sen.absentScans1);

    const filtered = q('sensorsFiltered');
    if (filtered) filtered.textContent = s.temperatureValid ? s.filteredTemperature.toFixed(2) + ' °C' : '--.-- °C';
    const avg = q('sensorsAvg');
    if (avg) avg.textContent = s.temperatureValid ? s.temperature.toFixed(2) + ' °C' : '--.-- °C';

    const recSamples = s.recoverySamples !== undefined ? s.recoverySamples : sen.recoverySamples;
    const recLine = q('recoveryLine');
    if (recSamples !== undefined && recSamples > 0 && recSamples < 5) {
      recLine.hidden = false; q('recoverySamples').textContent = recSamples;
    } else if (recSamples >= 5 && (s.sensor0 || s.sensor1)) {
      recLine.hidden = false; q('recoverySamples').textContent = recSamples;
    } else recLine.hidden = true;

    const dv = q('sensorDivergence');
    if (dv) {
      const ch = s.outlierChannel;
      const excluded = ch === 0 || ch === 1;
      const has = s.divergenceSeconds > 0 || excluded;
      dv.hidden = !has;
      if (has) {
        dv.textContent = ch === 0 ? 'датчик 1 отклонён'
          : (ch === 1 ? 'датчик 2 отклонён' : 'расхождение датчиков');
        dv.className = 'pill warn';
      }
    }

    const backupOn = s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE';
    const card = q('backupCard');
    card.hidden = !backupOn;
    if (!backupOn) return;

    const b = s.backup || {};
    q('backupPhase').textContent = b.phase || '—';
    if (b.suspended) {
      q('backupElapsed').textContent = 'нагрев приостановлен';
      q('backupRemaining').textContent = 'регулирование выключено';
      q('backupDuration').textContent = '';
    } else {
      q('backupElapsed').textContent = 'прошло ' + (b.phaseElapsed || '00:00:00');
      q('backupRemaining').textContent = b.phaseRemaining || '—';
      q('backupDuration').textContent = 'из ' + (b.phaseDuration || '00:00:00');
    }

    const reasonEl = q('backupReason');
    if (b.coldStart) {
      reasonEl.textContent = 'Длительности фаз фиксированные: 30 мин нагрев, 30 мин остывание. '
        + 'История циклов не использовалась — после загрузки не было ни одного измерения.';
    } else if (b.lastTempValid) {
      const age = b.lastTempAgeMinutes !== undefined ? T.fmtDur(b.lastTempAgeMinutes * 60) : T.fmtDur(b.lastTempAgeSeconds);
      reasonEl.textContent = `Обратной связи нет. Последнее измерение ${b.lastTemperature !== undefined ? b.lastTemperature.toFixed(2) : '—'} °C `
        + `было ${age} назад; фазы идут по длительностям последних успешных циклов.`;
    } else {
      reasonEl.textContent = 'Обратной связи нет: ни одного достоверного измерения с загрузки. '
        + 'Длительности фаз фиксированные.';
    }

    q('backupCycles').textContent =
      `Справочно: взвешенная оценка нагрева ${b.estimatedHeating || '—'} · оценка остывания ${b.estimatedCooling || '—'}`
      + ` · доступных циклов: ${T.state.cyc.heating} нагрев / ${T.state.cyc.cooling} остывание · веса ${T.state.cyc.weights}`;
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
        <div class="stat-row"><span class="k">Filtered</span><span class="v" id="sensorsFiltered">—</span></div>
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
        <h2>⚠ Sensor backup</h2>
        <div class="warn banner" style="margin:0 0 12px">Оба датчика недоступны. Управление ведётся по
          таймеру: фазы чередуются по длительностям последних успешных циклов.</div>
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
