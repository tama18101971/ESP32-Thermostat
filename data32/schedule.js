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

  function renderEditor() {
    const box = q('schedPoints');
    if (!box) return;
    if (!sched.points.length) {
      box.innerHTML = '<div class="small">Точек нет. Добавьте первую — расписание станет '
        + 'суточным: уставка между точками постоянна.</div>';
      return;
    }
    box.innerHTML = sched.points.map((p, i) => `
      <div class="sched-pt" data-i="${i}">
        <input type="time" class="sp-min" value="${T.minStr(p.minute)}" step="60"
               aria-label="Время точки ${i + 1}">
        <input type="number" class="sp-val" value="${(p.setpoint / 100).toFixed(2)}"
               step="0.01" min="10" max="30" aria-label="Уставка точки ${i + 1}">
        <span class="unit">°C</span>
        <button type="button" class="sched-x" data-del="${i}"
                aria-label="Удалить точку ${i + 1}">×</button>
      </div>`).join('');
  }

  function markDirty() {
    sched.dirty = true;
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

    // Чекбокс «Расписание включено» следует за ЖИВЫМ состоянием: его могли
    // переключить извне (HA через MQTT, другая вкладка). Без этого страница
    // противоречила себе — текст «Расписание выключено», а галочка стоит, и
    // лечила это только перезагрузка. Пока есть несохранённые правки или поле в
    // фокусе — не трогаем (иначе затрём ввод пользователя).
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
        // keepCheckbox — сразу после «Сохранить»: ответ PUT уходит ДО применения
        // команды, поэтому повторное чтение может вернуть СТАРОЕ enabled и
        // откатить только что поставленную галочку (владелец описал это как
        // «кнопка Сохранить работает странно»). Не трогаем её: живой кадр WS
        // (поле se) подтвердит истинное состояние за ~1 с.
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
      await load(true);   // точки перечитываем, галочку НЕ трогаем (см. load)
      // [находка владельца 19.10.2026] Снимок обновляется и после записи
      // расписания во Flash: счётчик «Записи в Flash» на «Системе» не ждёт
      // ближайший 30-секундный опрос.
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
      <section class="card span2">
        <h2>Расписание</h2>
        <div class="ctrl switch">
          <label for="schedEnabled">Расписание включено</label>
          <input type="checkbox" id="schedEnabled" class="toggle" role="switch">
        </div>

        <div class="grid2">
          <div><div class="label">Ручная уставка</div><div class="value sm" id="schedManual">—</div></div>
          <div><div class="label">Действующая уставка</div><div class="value sm" id="schedActive">—</div></div>
        </div>

        <div class="row small" id="schedState">—</div>
        <div class="row small" id="schedNext">—</div>

        <h3 class="label">Точки расписания</h3>
        <div id="schedPoints" class="sched-pts"></div>

        <div class="btnrow">
          <button id="btnSchedAdd" class="btn" type="button">Добавить точку</button>
          <button id="btnSchedSave" class="btn primary" type="button">Сохранить</button>
        </div>
        <div class="row small" id="schedSaveState">
          Изменения применяются сразу и записываются во Flash через 5 с без изменений.
        </div>
      </section>`;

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
