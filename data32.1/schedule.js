'use strict';
// Страница «Расписание» (UI 4.0).
// Тепловая суточная шкала с цветовым кодированием температуры и маркером «СЕЙЧАС».
// Контракт: GET /api/schedule отдаёт уставки в сотых градуса, PUT принимает в градусах.
(function () {
  const T = window.TH;
  let root = null;
  let clockTimer = null;
  const sched = { points: [], enabled: false, dirty: false, loaded: false };
  const q = (id) => root && root.querySelector('#' + id);

  function tempColor(t) {
    const f = Math.min(1, Math.max(0, (t - 16) / 10));
    const r = Math.round(68 + f * 187);
    const g = Math.round(132 - f * 28);
    const b = Math.round(212 - f * 174);
    return `rgb(${r},${g},${b})`;
  }

  function syncNowMarker() {
    const marker = q('schedNowMarker');
    if (!marker) return;
    if (T.hasFreshState() && T.state.clock.valid && T.state.clock.epoch) {
      const m = T.nextPointMinute(T.state.clock.epoch);
      marker.hidden = false;
      const position = (m / 1440 * 100).toFixed(2) + '%';
      marker.style.left = position;
      q('schedNowLabel').style.setProperty('--sched-now-position', position);
      q('schedNowLabel').hidden = false;
    } else {
      marker.hidden = true;
      q('schedNowLabel').hidden = true;
    }
  }

  function renderTimeline() {
    const bar = q('schedTimeline');
    if (!bar) return;
    const validPoints = sched.points.filter((p) => Number.isInteger(p.minute) && Number.isFinite(p.setpoint));
    if (!validPoints.length) {
      bar.innerHTML = '<div style="padding:0.85rem;text-align:center;color:var(--faint);font-size:0.82rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line)">Расписание не задано — постоянная уставка 24 ч</div>';
      return;
    }
    const sorted = validPoints.sort((a, b) => a.minute - b.minute);
    let segs = '';
    const lastSp = sorted[sorted.length - 1].setpoint / 100;

    let prevMin = 0;
    let prevSp = lastSp;

    for (let i = 0; i < sorted.length; i++) {
      const p = sorted[i];
      const dur = p.minute - prevMin;
      if (dur > 0) {
        const pct = (dur / 1440 * 100).toFixed(2);
        segs += `<div class="sched-seg" style="width:${pct}%;background:${tempColor(prevSp)}" title="${T.minStr(prevMin)}–${T.minStr(p.minute)}: ${prevSp.toFixed(1)}°C">${dur >= 110 ? prevSp.toFixed(1) + '°' : ''}</div>`;
      }
      prevMin = p.minute;
      prevSp = p.setpoint / 100;
    }
    const rem = 1440 - prevMin;
    if (rem > 0) {
      const pct = (rem / 1440 * 100).toFixed(2);
      segs += `<div class="sched-seg" style="width:${pct}%;background:${tempColor(prevSp)}" title="${T.minStr(prevMin)}–24:00: ${prevSp.toFixed(1)}°C">${rem >= 110 ? prevSp.toFixed(1) + '°' : ''}</div>`;
    }

    bar.innerHTML = `
      <div class="sched-ribbon-wrap">
        <div class="sched-now" id="schedNowMarker" hidden></div>
        <span class="sched-now-label" id="schedNowLabel" hidden>Сейчас</span>
        <div class="sched-ribbon">${segs}</div>
        <div class="sched-axis tabular"><span>00:00</span><span>06:00</span><span>12:00</span><span>18:00</span><span>24:00</span></div>
      </div>`;
    syncNowMarker();
  }

  function renderEditor() {
    const box = q('schedPoints');
    const cnt = q('schedPointCount');
    if (cnt) T.setText(cnt, `${sched.points.length} / 8`);
    renderTimeline();
    if (!box) return;
    if (!sched.points.length) {
      box.innerHTML = '<div class="small" style="padding:1rem;text-align:center;color:var(--muted);background:var(--surface-hover);border-radius:var(--radius-sm);border:1px dashed var(--line)">'
        + 'Точек нет. Добавьте первую — расписание станет суточным: уставка между точками постоянна.</div>';
      return;
    }
    const limits = T.state.limits || { setpointMin: 10, setpointMax: 30 };
    box.innerHTML = sched.points.map((p, i) => `
      <div class="sched-pt" data-i="${i}">
        <span class="tabular sched-pt-num">#${i + 1}</span>
        <input type="time" class="sp-min tabular" value="${T.minStr(p.minute)}" step="60"
               aria-label="Время точки ${i + 1}">
        <input type="number" class="sp-val tabular" value="${Number.isFinite(p.setpoint) ? (p.setpoint / 100).toFixed(2) : ''}"
               step="0.01" min="${limits.setpointMin}" max="${limits.setpointMax}" aria-label="Уставка точки ${i + 1}">
        <span class="unit">°C</span>
        <button type="button" class="sched-x" data-del="${i}"
                aria-label="Удалить точку ${i + 1}" title="Удалить точку">×</button>
      </div>`).join('');
  }

  function markDirty() {
    sched.dirty = true;
    renderTimeline();
    if (q('schedSaveState')) T.setText(q('schedSaveState'), 'Есть несохранённые правки. Нажмите «Сохранить».');
  }

  function renderLive(s) {
    if (!root) return;
    syncNowMarker();
    const manual = (typeof s.setpoint === 'number') ? s.setpoint : null;
    const active = T.activeSetpointOf(s);
    if (q('schedManual')) T.setText(q('schedManual'), (manual === null ? '—' : manual.toFixed(2) + ' °C'));
    if (q('schedActive')) T.setText(q('schedActive'), (active === null ? '—' : active.toFixed(2) + ' °C'));
    const sc = s.schedule || {};
    if (q('schedState')) T.setText(q('schedState'), T.SCHED_STATE_TEXT[sc.state] || T.SCHED_STATE_TEXT.off);

    const en = q('schedEnabled');
    if (en && !sched.dirty && document.activeElement !== en) en.checked = !!sc.enabled;

    const next = q('schedNext');
    if (!next) return;
    if (sc.state === 'active' && sc.nextChange) {
      T.setText(next, `Следующая смена: ${T.dateTimeStr(sc.nextChange)} (${T.minStr(T.nextPointMinute(sc.nextChange))})`);
    } else if (sc.state === 'no-time') T.setText(next, 'Следующая смена неизвестна: нет времени.');
    else if (sc.state === 'unverified-time') T.setText(next, 'Следующая смена неизвестна: время не подтверждено.');
    else T.setText(next, 'Следующая смена: расписание выключено.');
  }

  async function load(keepCheckbox) {
    try {
      const r = await T.getJSON('/api/schedule');
      if (!sched.dirty) {
        sched.points = (r.points || []).map((p) => ({ minute: p.minute, setpoint: p.setpoint }));
        sched.enabled = !!r.enabled;
        const en = q('schedEnabled');
        if (en && !keepCheckbox && document.activeElement !== en) en.checked = !!r.enabled;
      }
      sched.loaded = true;
      renderEditor();
    } catch (e) {
      console.warn('Расписание: не удалось получить /api/schedule —', e.message);
    }
  }

  async function save() {
    const minutes = [], setpoints = [];
    const limits = T.state.limits || { setpointMin: 10, setpointMax: 30 };
    for (const p of sched.points) {
      if (!Number.isInteger(p.minute)) { T.toast('У одной из точек не задано время', 'error'); return; }
      if (!Number.isFinite(p.setpoint) || p.setpoint / 100 < limits.setpointMin || p.setpoint / 100 > limits.setpointMax) {
        T.toast('Проверьте уставку каждой точки расписания.', 'error');
        return;
      }
      minutes.push(p.minute);
      setpoints.push(p.setpoint / 100);
    }
    try {
      const res = await T.putJSON('/api/schedule', {
        enabled: q('schedEnabled').checked, minutes, setpoints,
      });
      sched.dirty = false;
      await load(true);
      setTimeout(() => T.refreshStatus(), 6500);
      T.setText(q('schedSaveState'),
        `Принято: точек ${res.count}. Устройство запишет во Flash через 5 с без изменений.`);
      T.toast('Расписание сохранено', 'ok');
    } catch (e) {
      T.setText(q('schedSaveState'), 'Ошибка сохранения: ' + e.message);
      T.toast('Ошибка сохранения расписания: ' + e.message, 'error');
    }
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <div class="grid">
        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${T.icon('schedule')}<span>Суточное расписание</span></h2>
            <span class="pill" id="schedPointCount">0 / 8</span>
          </div>

          <div class="ctrl switch" style="padding:0.65rem 0;border-bottom:1px solid var(--line-light)">
            <div>
              <label for="schedEnabled" style="font-weight:600;font-size:0.95rem">Расписание активно</label>
              <div class="hint" style="margin-top:2px;font-size:0.8rem;color:var(--muted)">Автоматическая смена уставки по суточным точкам</div>
            </div>
            <input type="checkbox" id="schedEnabled" class="toggle" role="switch">
          </div>

          <div class="mini-grid">
            <div class="mini-tile">
              <div class="mt-k">Ручная уставка</div>
              <div class="mt-v tabular" id="schedManual">—</div>
            </div>
            <div class="mini-tile">
              <div class="mt-k">Действующая уставка</div>
              <div class="mt-v tabular" id="schedActive" style="color:var(--accent)">—</div>
            </div>
          </div>

          <div class="row small" id="schedState" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted)">—</div>
          <div class="row small" id="schedNext" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted)">—</div>

          <div style="margin-top:0.25rem">
            <h3 class="label" style="margin-bottom:0.45rem">Суточный профиль</h3>
            <div id="schedTimeline"></div>
          </div>

          <div style="margin-top:0.5rem">
            <h3 class="label" style="margin-bottom:0.45rem">Точки переключения</h3>
            <div id="schedPoints" class="sched-pts"></div>
          </div>

          <div class="btnrow">
            <button id="btnSchedAdd" class="btn" type="button">${T.icon('plus')} Добавить точку</button>
            <button id="btnSchedSave" class="btn primary" type="button">Сохранить</button>
          </div>

          <div class="row small" id="schedSaveState" style="padding:0.72rem 0.95rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line);color:var(--muted)">
            Изменения применяются сразу и записываются во Flash через 5 с без изменений.
          </div>
        </section>
      </div>`;

    q('schedPoints').addEventListener('input', (ev) => {
      const row = ev.target.closest('.sched-pt');
      if (!row) return;
      const i = parseInt(row.dataset.i, 10);
      if (isNaN(i) || !sched.points[i]) return;
      if (ev.target.classList.contains('sp-min')) sched.points[i].minute = T.parseMinStr(ev.target.value);
      else if (ev.target.classList.contains('sp-val')) sched.points[i].setpoint = Math.round(parseFloat(ev.target.value) * 100);
      markDirty();
    });

    q('schedPoints').addEventListener('click', async (ev) => {
      const btn = ev.target.closest('[data-del]');
      if (!btn) return;
      const i = parseInt(btn.dataset.del, 10);
      if (isNaN(i) || !sched.points[i]) return;
      const p = sched.points[i];
      const last = sched.points.length <= 1;
      const ok = await T.askConfirm({
        title: 'Удалить точку расписания?',
        text: `${T.minStr(p.minute)} — уставка ${(p.setpoint / 100).toFixed(2)} °C. `
          + (last
              ? 'Это последняя точка: расписание станет пустым, и до нового сохранения действует ручная уставка.'
              : 'Изменение попадёт на устройство только после нажатия «Сохранить».'),
        okText: 'Удалить',
      });
      if (!ok) return;
      sched.points.splice(i, 1);
      markDirty();
      renderEditor();
    });

    q('btnSchedAdd').addEventListener('click', () => {
      if (sched.points.length >= 8) { T.toast('Больше восьми точек устройство не хранит', 'warn'); return; }
      sched.points.push({ minute: 8 * 60, setpoint: 2100 });
      markDirty();
      renderEditor();
    });
    q('btnSchedSave').addEventListener('click', save);
    q('schedEnabled').addEventListener('change', markDirty);

    if (T.state.last) renderLive(T.state.last);
    load();
    clockTimer = setInterval(syncNowMarker, 2000);
  }

  function unmount() {
    clearInterval(clockTimer);
    root = null;
  }

  T.register('schedule', { mount, unmount, live: renderLive });
})();