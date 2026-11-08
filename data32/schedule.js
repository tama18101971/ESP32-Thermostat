'use strict';
// Страница «Расписание» (UI 3.x). Точки правятся локально и уходят на
// устройство только по кнопке «Сохранить». Расписание меняет ТОЛЬКО уставку;
// реле не трогает.
//
// ЛОВУШКА КОНТРАКТА (оплачена дефектом 05.10.2026): GET /api/schedule отдаёт
// уставки в СОТЫХ градуса, а PUT /api/schedule принимает setpoints в ГРАДУСАХ.
// Храним сотые, перед отправкой делим на 100. Пустой массив точек — законная
// команда «очистить расписание», а не ошибка.
(function () {
  const T = window.TH;
  let root = null;
  const sched = { points: [], enabled: false, dirty: false, loaded: false };
  const q = (id) => root && root.querySelector('#' + id);

  function renderTimeline() {
    const bar = q('schedTimeline');
    if (!bar) return;
    if (!sched.points.length) {
      bar.innerHTML = '<div style="padding:0.75rem;text-align:center;color:var(--faint);font-size:0.8rem">Расписание не задано — постоянная уставка 24 ч</div>';
      return;
    }
    const sorted = sched.points.slice().sort((a, b) => a.minute - b.minute);
    let h = '<div class="sched-bar" style="display:flex;height:24px;border-radius:var(--radius-xs);overflow:hidden;border:1px solid var(--line);background:var(--surface-hover);position:relative">';
    const lastSp = sorted[sorted.length - 1].setpoint / 100;

    let prevMin = 0;
    let prevSp = lastSp; // Wrap-around midnight

    for (let i = 0; i < sorted.length; i++) {
      const p = sorted[i];
      const dur = p.minute - prevMin;
      if (dur > 0) {
        const pct = (dur / 1440 * 100).toFixed(1);
        h += `<div style="width:${pct}%;background:var(--accent-soft);border-right:1px solid var(--line);display:flex;align-items:center;justify-content:center;font-size:0.68rem;font-weight:700;color:var(--accent);overflow:hidden" title="${T.minStr(prevMin)}–${T.minStr(p.minute)}: ${prevSp.toFixed(1)}°C">${prevSp.toFixed(1)}°</div>`;
      }
      prevMin = p.minute;
      prevSp = p.setpoint / 100;
    }
    const rem = 1440 - prevMin;
    if (rem > 0) {
      const pct = (rem / 1440 * 100).toFixed(1);
      h += `<div style="width:${pct}%;background:var(--accent-soft);display:flex;align-items:center;justify-content:center;font-size:0.68rem;font-weight:700;color:var(--accent);overflow:hidden" title="${T.minStr(prevMin)}–24:00: ${prevSp.toFixed(1)}°C">${prevSp.toFixed(1)}°</div>`;
    }
    h += '</div>';
    h += '<div style="display:flex;justify-content:space-between;font-size:0.7rem;color:var(--faint);margin-top:4px"><span class="tabular">00:00</span><span class="tabular">06:00</span><span class="tabular">12:00</span><span class="tabular">18:00</span><span class="tabular">24:00</span></div>';
    bar.innerHTML = h;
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
    box.innerHTML = sched.points.map((p, i) => `
      <div class="sched-pt" data-i="${i}">
        <span class="tabular sched-pt-num">#${i + 1}</span>
        <input type="time" class="sp-min tabular" value="${T.minStr(p.minute)}" step="60"
               aria-label="Время точки ${i + 1}">
        <input type="number" class="sp-val tabular" value="${(p.setpoint / 100).toFixed(2)}"
               step="0.01" min="10" max="30" aria-label="Уставка точки ${i + 1}">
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
    for (const p of sched.points) {
      if (p.minute === null || p.minute === undefined) { T.toast('У одной из точек не задано время', 'error'); return; }
      minutes.push(p.minute);
      setpoints.push(p.setpoint / 100);   // контракт: PUT принимает ГРАДУСЫ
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

          <div class="grid" style="grid-template-columns: repeat(auto-fit, minmax(220px, 1fr)); gap: 1rem; margin-top: 0.5rem;">
            <div style="background:var(--surface-hover);padding:0.85rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line)">
              <div class="label" style="font-size:0.75rem;color:var(--muted);text-transform:uppercase;font-weight:700">Ручная уставка</div>
              <div class="value tabular" id="schedManual" style="font-size:1.35rem;font-weight:700;color:var(--fg);margin-top:0.25rem">—</div>
            </div>
            <div style="background:var(--surface-hover);padding:0.85rem 1rem;border-radius:var(--radius-sm);border:1px solid var(--line)">
              <div class="label" style="font-size:0.75rem;color:var(--muted);text-transform:uppercase;font-weight:700">Действующая уставка</div>
              <div class="value tabular" id="schedActive" style="font-size:1.35rem;font-weight:700;color:var(--setp);margin-top:0.25rem">—</div>
            </div>
          </div>

          <div class="row small" id="schedState" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.5rem">—</div>
          <div class="row small" id="schedNext" style="padding:0.65rem 0.85rem;background:var(--surface-hover);border-radius:var(--radius-xs);color:var(--muted);margin-top:0.35rem">—</div>

          <div style="margin-top:1rem">
            <h3 class="label" style="margin-bottom:0.5rem;text-transform:uppercase;font-size:0.75rem;font-weight:700;color:var(--muted)">Суточный профиль</h3>
            <div id="schedTimeline"></div>
          </div>

          <div style="margin-top:1.25rem">
            <h3 class="label" style="margin-bottom:0.5rem;text-transform:uppercase;font-size:0.75rem;font-weight:700;color:var(--muted)">Точки переключения</h3>
            <div id="schedPoints" class="sched-pts"></div>
          </div>

          <div class="btnrow" style="margin-top:1.25rem">
            <button id="btnSchedAdd" class="btn" type="button">${T.icon('plus')} Добавить точку</button>
            <button id="btnSchedSave" class="btn primary" type="button">Сохранить</button>
          </div>

          <div class="row small" id="schedSaveState" style="margin-top:0.85rem;padding:0.75rem 1rem;background:var(--surface-hover);border-radius:var(--radius-sm);border:1px solid var(--line);color:var(--muted)">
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
  }

  function unmount() { root = null; }

  T.register('schedule', { mount, unmount, live: renderLive });
})();
