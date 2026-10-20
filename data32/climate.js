'use strict';
// Страница «Климат» (UI 3.x): ручная уставка, гистерезис, K, регулирование.
// Показывает РУЧНУЮ и ДЕЙСТВУЮЩУЮ уставки раздельно: если расписание меняет
// уставку, ползунок всё равно остаётся ручным, и это должно быть видно.
// Контракт: PUT /api/settings {setpoint|hysteresis|k|autoMode} — частичный,
// ответ содержит применённые значения; запись во Flash — через 5 с без правок.
(function () {
  const T = window.TH;
  let root = null;
  let saveTimer = null;
  const localDirty = new Set();
  let settingsDirtyLocal = false;
  let limits = null;

  const q = (id) => root && root.querySelector('#' + id);

  function setInput(name, value) {
    const r = q(name), n = q(name + 'Num');
    if (r && document.activeElement !== r) r.value = value;
    if (n && document.activeElement !== n) n.value = Number(value).toFixed(2);
  }

  function markSave() { settingsDirtyLocal = true; if (q('saveState')) T.setText(q('saveState'), 'Изменение ожидает сохранения…'); }

  function scheduleSave(field) {
    localDirty.add(field);
    markSave();
    clearTimeout(saveTimer);
    saveTimer = setTimeout(doSave, 500);
  }

  async function doSave() {
    const body = {};
    if (localDirty.has('setpoint')) body.setpoint = parseFloat(q('setpoint').value);
    if (localDirty.has('hysteresis')) body.hysteresis = parseFloat(q('hysteresis').value);
    if (localDirty.has('k')) body.k = parseFloat(q('k').value);
    if (localDirty.has('autoMode')) body.autoMode = q('autoMode').checked;
    if (!Object.keys(body).length) { settingsDirtyLocal = false; return; }
    try {
      const res = await T.putJSON('/api/settings', body);
      settingsDirtyLocal = false;
      localDirty.clear();
      const cur = `${res.settings.setpoint} / ${res.settings.hysteresis} / ${res.settings.k}`;
      T.setText(q('saveState'), `Применено (${cur}). Запись во Flash через 5 с…`);
      setTimeout(async () => {
        try {
          // [находка владельца 19.10.2026] Снимок обновляется и в общем
          // состоянии: иначе счётчик «Записи в Flash» на «Системе» ждал
          // ближайший 30-секундный опрос или F5.
          await T.refreshStatus();
          const st = T.state.last || {};
          if (!T.state.httpAlive) {
            T.setText(q('saveState'), `Применено (${cur}). Состояние записи проверить не удалось.`);
          } else if (st.system && st.system.settingsDirty) {
            T.setText(q('saveState'), `Не записано во Flash (устройство сообщает об отказе; ${cur}). Смотрите журнал.`);
          } else {
            T.setText(q('saveState'), `Сохранено во Flash (${cur}).`);
          }
        } catch (e) {
          T.setText(q('saveState'), `Применено (${cur}). Состояние записи проверить не удалось.`);
        }
      }, 6500);
    } catch (e) {
      T.setText(q('saveState'), 'Ошибка сохранения: ' + e.message);
    }
  }

  function applyLimits() {
    if (!limits) return;
    T.setText(q('setpointHint'), `${limits.setpointMin} … ${limits.setpointMax} °C`);
    T.setText(q('hysteresisHint'), `${limits.hysteresisMin} … ${limits.hysteresisMax} °C`);
    T.setText(q('kHint'), `${limits.kMin.toFixed(2)} … ${limits.kMax.toFixed(2)}`);
  }

  function bindRange(name) {
    const r = q(name), n = q(name + 'Num');
    const onChange = (v) => {
      const clamped = Math.min(parseFloat(r.max), Math.max(parseFloat(r.min), v));
      if (!isNaN(clamped)) { r.value = clamped; n.value = clamped.toFixed(2); scheduleSave(name); }
    };
    r.addEventListener('input', () => { n.value = parseFloat(r.value).toFixed(2); scheduleSave(name); });
    n.addEventListener('input', () => { const v = parseFloat(n.value); if (!isNaN(v)) { r.value = v; scheduleSave(name); } });
    r.addEventListener('change', () => onChange(parseFloat(r.value)));
    n.addEventListener('change', () => onChange(parseFloat(n.value)));
  }

  function activeNote(s) {
    const manual = (typeof s.setpoint === 'number') ? s.setpoint : null;
    const active = T.activeSetpointOf(s);
    // Расписание ведёт уставку (sc = active) — ручная уставка не действует, и
    // ползунок с полом выключаются, а причина объясняется под ними. Иначе
    // ползунок двигается, значение в поле меняется, в ответ — тишина: ручная
    // уставка применена, но её перебивает расписание.
    const off = T.scheduleOverrides(s);
    const note = q('setpointActiveNote');
    if (note) {
      if (off && manual !== null && active !== null) {
        note.hidden = false;
        note.innerHTML = `Расписание ведёт уставку: сейчас действует `
          + `<b>${active.toFixed(2)} °C</b>, ручная <b>${manual.toFixed(2)} °C</b> `
          + `не применяется — ползунок и поле отключены до выключения расписания. `
          + `<a href="#/schedule">Расписание →</a>`;
      } else {
        note.hidden = true;
      }
    }
    const r = q('setpoint'), n = q('setpointNum');
    if (r) r.disabled = off;
    if (n) n.disabled = off;
    const act = q('activeSp');
    if (act) T.setText(act, (active === null ? '—' : active.toFixed(2) + ' °C'));
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2" id="climateCard">
        <h2>Управление отоплением</h2>

        <div class="ctrl switch">
          <label for="autoMode">Регулирование (автоматический режим)</label>
          <input type="checkbox" id="autoMode" class="toggle" role="switch" checked>
        </div>
        <div class="row small">Выкл — реле удерживается выключенным, фазы резервного
          режима замораживаются. Это «ручной OFF», а не пауза одного цикла.</div>

        <div class="ctrl">
          <label for="setpoint">Ручная уставка <span class="hint" id="setpointHint">10 … 30 °C</span></label>
          <div class="ctrl-row">
            <input type="range" id="setpoint" min="10" max="30" step="0.01" value="25" aria-label="Ручная уставка, ползунок">
            <input type="number" id="setpointNum" min="10" max="30" step="0.01" value="25.00" aria-label="Ручная уставка, значение">
          </div>
        </div>

        <div class="stat-row"><span class="k">Действующая уставка</span><span class="v" id="activeSp">—</span></div>
        <div class="row small" id="setpointActiveNote" hidden></div>

        <div class="ctrl">
          <label for="hysteresis">Гистерезис <span class="hint" id="hysteresisHint">0.10 … 2.00 °C</span></label>
          <div class="ctrl-row">
            <input type="range" id="hysteresis" min="0.1" max="2" step="0.01" value="0.5" aria-label="Гистерезис, ползунок">
            <input type="number" id="hysteresisNum" min="0.1" max="2" step="0.01" value="0.50" aria-label="Гистерезис, значение">
          </div>
        </div>

        <div class="ctrl">
          <label for="k">K — скорость изменения <span class="hint" id="kHint">0.00 … 1.00</span></label>
          <div class="ctrl-row">
            <input type="range" id="k" min="0" max="1" step="0.01" value="0.5" aria-label="K, ползунок">
            <input type="number" id="kNum" min="0" max="1" step="0.01" value="0.50" aria-label="K, значение">
          </div>
        </div>

        <div class="row small" id="saveState">Изменения сохраняются в Flash через 5 с после последнего изменения.</div>
      </section>`;

    bindRange('setpoint');
    bindRange('hysteresis');
    bindRange('k');
    q('autoMode').addEventListener('change', () => scheduleSave('autoMode'));

    if (T.state.last) live(T.state.last);
    loadSettings();
  }

  async function loadSettings() {
    try {
      const s = await T.getJSON('/api/settings');
      settingsDirtyLocal = false;
      localDirty.clear();
      setInput('setpoint', s.setpoint);
      setInput('hysteresis', s.hysteresis);
      setInput('k', s.k);
      if (q('autoMode')) q('autoMode').checked = !!s.autoMode;
      limits = s.limits || null;
      T.state.limits = limits;
      applyLimits();
    } catch (e) { }
  }

  function live(s) {
    if (!root) return;
    activeNote(s);
    if (!settingsDirtyLocal) {
      setInput('setpoint', s.setpoint);
      setInput('hysteresis', s.hysteresis);
      setInput('k', s.k);
      if (q('autoMode') && document.activeElement !== q('autoMode')) q('autoMode').checked = !!s.autoMode;
    }
  }

  function unmount() { clearTimeout(saveTimer); root = null; }

  T.register('climate', { mount, unmount, live });
})();
