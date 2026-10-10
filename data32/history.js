'use strict';
// Страница «История» (UI 3.x): последние циклы, истории нагрева/остывания
// и общий журнал. Данные — GET /api/history; живые поля (текущий и последние
// циклы) приходят кадром WS через live(s), таблицы перечитываются раз в 60 с.
// Циклы без endEpoch — честные: устройство работало без часов, и даты нет,
// а не «01.01.1970» (прошивка такие поля просто не отдаёт).
(function () {
  const T = window.TH;
  let root = null;
  let timer = null;
  const q = (id) => root && root.querySelector('#' + id);

  function fillList(id, arr) {
    const body = q(id);
    if (!body) return;
    if (!arr.length) { body.innerHTML = '<tr class="empty"><td colspan="2">нет данных</td></tr>'; return; }
    body.innerHTML = arr.slice().reverse().map((c) => {
      const hasTime = !!c.endEpoch;
      const start = hasTime && c.startLocal ? c.startLocal.slice(11) : null;
      const title = hasTime && c.startLocal ? `${c.startLocal} — ${T.fmtDur(c.seconds)}` : 'время неизвестно';
      return `<tr title="${T.esc(title)}">
        <td${hasTime && start ? '' : ' class="no-time"'}>${start || '—'}</td>
        <td class="ta-r">${T.fmtDur(c.seconds)}</td>
      </tr>`;
    }).join('');
  }

  function fillCycleTable(h) {
    const body = q('cycTableBody');
    if (!body) return;
    const rows = [];
    const push = (c, type) => {
      if (!c) return;
      const hasTime = !!c.endEpoch;
      // [D-07] Начало берётся ТОЛЬКО из startEpoch. Подставлять сюда конец
      // нельзя: цикл охлаждения писался с началом, равным концу, и таблица
      // показывала бы «одно и то же время» у нагрева и остывания. Нет начала
      // (запись устаревшего образца, цикл начат до первой синхронизации) —
      // прочерк, как в списках выше.
      const startEpoch = c.startEpoch || 0;
      rows.push({
        epoch: c.endEpoch || 0,
        date: hasTime ? T.dateStr(startEpoch || c.endEpoch) : '—',
        start: hasTime && startEpoch ? T.timeStr(startEpoch).slice(0, 8) : '—',
        type,
        dur: c.seconds !== undefined ? T.fmtDur(c.seconds) : (c.duration || '—'),
        cls: type === 'НАГРЕВ' ? 'typ-heat' : 'typ-cool',
      });
    };
    (h.cooling || []).forEach((c) => push(c, 'ОСТЫВАНИЕ'));
    (h.heating || []).forEach((c) => push(c, 'НАГРЕВ'));
    rows.sort((a, b) => b.epoch - a.epoch);

    if (!rows.length) {
      body.innerHTML = '<tr class="empty"><td colspan="4">нет данных</td></tr>';
      q('cycTableNote').hidden = true;
      return;
    }
    body.innerHTML = rows.map((r) => `<tr>
        <td>${r.date}</td><td>${r.start}</td>
        <td class="${r.cls}">${r.type}</td><td>${r.dur}</td>
      </tr>`).join('');

    const noStart = rows.filter((r) => r.start === '—').length;
    const note = q('cycTableNote');
    if (noStart > 0) {
      note.hidden = false;
      T.setText(note, `${noStart} из ${rows.length} циклов без даты начала: устройство работало `
        + `без часов (ни RTC, ни сети) либо запись устаревшего образца. Длительность `
        + `сохранена полностью — на неё опирается резервный режим.`);
    } else note.hidden = true;
  }

  async function loadHistory() {
    try {
      const h = await T.getJSON('/api/history');
      fillList('heatingList', h.heating || []);
      fillList('coolingList', h.cooling || []);
      T.state.cyc.heating = h.counts ? h.counts.heating : 0;
      T.state.cyc.cooling = h.counts ? h.counts.cooling : 0;
      T.state.cyc.weights = h.weights ? `[${h.weights.join(', ')}]` : '—';
      T.state.clock.offsetMin = h.utcOffsetMin || T.state.clock.offsetMin;
      fillCycleTable(h);
      if (T.state.last) live(T.state.last);
    } catch (e) { }
  }

  function live(s) {
    if (!root) return;
    T.setText(q('lastHeating'), s.lastHeating ? `${s.lastHeating} (${T.fmtMin(s.lastHeatingSeconds)})` : '—');
    T.setText(q('lastCooling'), s.lastCooling ? `${s.lastCooling} (${T.fmtMin(s.lastCoolingSeconds)})` : '—');
    T.setText(q('curCycle'), s.currentCycle || '--');

    const intr = q('interrupted');
    if (s.interruptedCycleSeconds > 0) {
      intr.hidden = false;
      T.setText(intr, `Предыдущая сессия закончилась незавершённым циклом (${T.fmtDur(s.interruptedCycleSeconds)}). `
        + `В историю он не записан — только завершённые циклы попадают в статистику.`);
    } else intr.hidden = true;

    const lost = q('lostCycles');
    if (s.lostCycleSeconds > 0) {
      lost.hidden = false;
      T.setText(lost, `Аварийные отключения отняли у отопления ${T.fmtDur(s.lostCycleSeconds)} `
        + `за текущую сессию. В историю это не записано (только завершённые циклы), `
        + `но время показано, чтобы потери не были молчаливыми.`);
    } else lost.hidden = true;
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Последние циклы</h2>
        <div class="grid2">
          <div><div class="label">Нагрев</div><div class="value sm" id="lastHeating">--</div></div>
          <div><div class="label">Остывание</div><div class="value sm" id="lastCooling">--</div></div>
        </div>
        <div class="stat-row"><span class="k">Текущий цикл</span><span class="v" id="curCycle">--</span></div>
        <div class="row small" id="interrupted" hidden></div>
        <div class="row small" id="lostCycles" hidden></div>
      </section>

      <section class="card span2">
        <h2>История циклов</h2>
        <div class="grid2">
          <div>
            <h3 class="label">Нагрев</h3>
            <div class="tbl-wrap"><table class="tbl">
              <thead><tr><th>Начало</th><th class="ta-r">Длит.</th></tr></thead>
              <tbody id="heatingList"><tr class="empty"><td colspan="2">нет данных</td></tr></tbody>
            </table></div>
          </div>
          <div>
            <h3 class="label">Остывание</h3>
            <div class="tbl-wrap"><table class="tbl">
              <thead><tr><th>Начало</th><th class="ta-r">Длит.</th></tr></thead>
              <tbody id="coolingList"><tr class="empty"><td colspan="2">нет данных</td></tr></tbody>
            </table></div>
          </div>
        </div>
      </section>

      <section class="card span2">
        <h2>Журнал циклов</h2>
        <div class="tbl-wrap">
          <table class="tbl">
            <thead><tr><th>Дата</th><th>Начало</th><th>Тип</th><th>Длительность</th></tr></thead>
            <tbody id="cycTableBody"><tr class="empty"><td colspan="4">нет данных</td></tr></tbody>
          </table>
        </div>
        <div class="row small" id="cycTableNote" hidden></div>
      </section>`;

    if (T.state.last) live(T.state.last);
    loadHistory();
    timer = setInterval(loadHistory, 60000);
  }

  function unmount() { clearInterval(timer); timer = null; root = null; }

  T.register('history', { mount, unmount, live });
})();
