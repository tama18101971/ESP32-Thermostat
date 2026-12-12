'use strict';

function climateView() {
  const route = '/api/settings', settings = required(route);
  const heading = title('02', 'Климат', 'Настройка терморегулирования.');
  if (!settings?.limits) return { html: heading + loadMessage(route) };
  const fields = [
    ['setpoint', 'Ручная уставка', ' °C'], ['hysteresis', 'Гистерезис', ' °C'], ['k', 'Коэффициент k', ''],
  ];
  const limits = settings.limits;
  const range = ([key, label, units]) => `<div class="edit5">
    <label for="climate_${key}">${label}<output id="output_${key}">${fmt(settings[key])}${units}</output></label>
    <input id="climate_${key}" type="range" min="${Number(limits[key + 'Min'])}" max="${Number(limits[key + 'Max'])}"
      step=".01" value="${Number(settings[key])}">
    <div class="captionline muted5"><span>${fmt(limits[key + 'Min'])}${units}</span><span>${fmt(limits[key + 'Max'])}${units}</span></div></div>`;
  return {
    html: heading + `<div class="split5">${stat('Активная уставка', '<span id="activeLive">' + deg(liveStatus().schedule.activeSetpoint) + '</span>')}
      ${stat('Ручная уставка', deg(settings.setpoint))}</div>
      <fieldset data-write="climate" disabled><form id="climateForm">${range(fields[0])}
      <details id="climateAdvanced" class="advanced"><summary>Расширенные настройки</summary>${fields.slice(1).map(range).join('')}</details>
      <label class="line5"><span>Режим регулирования</span><select id="autoMode">
      <option value="true" ${settings.autoMode ? 'selected' : ''}>Автоматический</option>
      <option value="false" ${settings.autoMode ? '' : 'selected'}>Отключен</option></select></label>
      ${saveButton('Применить настройки')}</form></fieldset>
      <p class="note5">Активная уставка может задаваться расписанием. Нагревом управляет термостат.</p>`,
    bind() {
      for (const [key, , units] of fields) {
        $('climate_' + key).oninput = event => setText('output_' + key, fmt(event.target.valueAsNumber) + units);
      }
      $('climateForm').onsubmit = event => {
        event.preventDefault();
        const payload = {};
        for (const [key] of fields) {
          const value = $('climate_' + key).valueAsNumber;
          if (!Number.isFinite(value) || value < limits[key + 'Min'] || value > limits[key + 'Max']) {
            return setNotice('Значение вне диапазона устройства.');
          }
          if (!equals(value, settings[key])) payload[key] = value;
        }
        const autoMode = $('autoMode').value === 'true';
        if (autoMode !== settings.autoMode) payload.autoMode = autoMode;
        void save(route, payload, { climate: true, form: event.currentTarget });
      };
    },
  };
}

const minutesLabel = minute => String(Math.floor(minute / 60)).padStart(2, '0') + ':' + String(minute % 60).padStart(2, '0');

function scheduleChart(points) {
  const sorted = points.filter(p => Number.isInteger(p.minute) && Number.isFinite(p.temperature))
    .sort((a, b) => a.minute - b.minute);
  if (!sorted.length) return '<p class="empty5">Нет точек расписания.</p>';
  const values = sorted.map(p => p.temperature);
  const low = Math.min(...values) - .5, high = Math.max(...values) + .5;
  const x = minute => 40 + minute / 1440 * 690, y = temp => 15 + (high - temp) / (high - low) * 122;
  let path = `M40 ${y(sorted.at(-1).temperature)}`;
  sorted.forEach(p => { path += ` H${x(p.minute)} V${y(p.temperature)}`; });
  path += ' H730';
  return `<svg class="graph5" viewBox="0 0 750 170" role="img" aria-label="Суточный график уставки">
    ${[0, 6, 12, 18, 24].map(h => `<path d="M${x(h * 60)} 12V140" stroke="var(--line)"/>
      <text x="${x(h * 60)}" y="160" font-size="12" text-anchor="middle" fill="var(--muted)">${minutesLabel(h * 60)}</text>`).join('')}
    <path d="${path} L730 140 H40 Z" fill="var(--accent)" opacity=".08"/>
    <path d="${path}" stroke="var(--accent)" stroke-width="2.5" fill="none"/>
    ${sorted.map(p => `<circle cx="${x(p.minute)}" cy="${y(p.temperature)}" r="3.5" fill="var(--accent)"/>
      <text x="${Math.max(45, Math.min(710, x(p.minute) + 14))}" y="${y(p.temperature) - 8}" font-size="12"
        fill="var(--muted)">${fmt(p.temperature)}</text>`).join('')}</svg>`;
}

function scheduleView() {
  const route = '/api/schedule', settings = required(route);
  const heading = title('03', 'Расписание', 'Один суточный профиль, до восьми точек переключения.');
  if (!settings?.limits || !Array.isArray(settings.points)) return { html: heading + loadMessage(route) };
  const points = settings.points.map(p => ({ minute: p.minute, temperature: p.setpoint / 100 }));
  const { setpointMin: min, setpointMax: max, maxPoints: limit } = settings.limits;
  const next = settings.state === 'active' && settings.nextChange && settings.nextChangeLocal ? settings.nextChangeLocal.slice(11, 16) : '—';
  return {
    html: heading + `<div class="split5 schedule-summary">${stat('Активная уставка', '<span id="activeLive">' + deg(settings.activeSetpoint) + '</span>')}
      ${stat('Следующее переключение', escapeHTML(next))}</div>
      <div id="scheduleChart"></div><fieldset data-write disabled><form id="scheduleForm">
      <label class="line5"><span>Расписание</span><select id="scheduleOn">
      <option value="true" ${settings.enabled ? 'selected' : ''}>Включено</option>
      <option value="false" ${settings.enabled ? '' : 'selected'}>Отключено</option></select></label>
      <div class="captionline" style="margin-top:20px"><strong>Точки переключения</strong><span class="muted5" id="pointCount"></span></div>
      <div id="pointRows"></div><div class="actions5">
      <button type="button" class="btn5" id="addPoint">＋ Точка</button><button type="submit" class="btn5 primary">Сохранить</button></div></form></fieldset>
      <p class="note5">${escapeHTML(scheduleState(settings.state))} · ${settings.timeTrusted ? 'Время подтверждено' :
        settings.timeKnown ? 'Время известно, ожидается проверка' : 'Время неизвестно'}.${settings.dirty ? ' Запись во flash ожидается.' : ''}</p>`,
    bind() {
      const preview = () => { $('scheduleChart').innerHTML = scheduleChart(points); };
      function editors() {
        $('pointRows').innerHTML = points.map((p, i) => `<div class="schedrow5">
          <input type="time" aria-label="Время точки ${i + 1}" required value="${Number.isInteger(p.minute) ? minutesLabel(p.minute) : ''}">
          <input type="number" aria-label="Уставка точки ${i + 1}, °C" min="${Number(min)}" max="${Number(max)}"
            step=".01" required value="${Number.isFinite(p.temperature) ? p.temperature : ''}">
          <button type="button" class="btn5 schedule-delete5" aria-label="Удалить точку ${i + 1}">
            <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8"
              stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false">
              <path d="M6 6L18 18M18 6L6 18"/>
            </svg></button></div>`).join('');
        setText('pointCount', points.length + ' / ' + limit);
        $('addPoint').disabled = points.length >= limit;
        [...$('pointRows').children].forEach((editor, i) => {
          const [time, temp, remove] = editor.children;
          time.oninput = () => {
            const [h, m] = time.value.split(':').map(Number);
            points[i].minute = h * 60 + m;
            preview();
          };
          temp.oninput = () => {
            points[i].temperature = temp.valueAsNumber;
            preview();
          };
          remove.onclick = () => {
            points.splice(i, 1);
            $('scheduleForm').dataset.edited = 'true';
            pageDirty = true;
            editors();
            updateControls();
            ($('pointRows').children[i]?.firstElementChild || $('addPoint')).focus();
          };
        });
        preview();
      }
      $('addPoint').onclick = () => {
        let time = 0;
        while (points.some(p => p.minute === time)) time += 30;
        points.push({ minute: time, temperature: liveStatus().setpoint ?? min });
        $('scheduleForm').dataset.edited = 'true';
        pageDirty = true;
        editors();
        updateControls();
        $('pointRows').lastElementChild.firstElementChild.focus();
      };
      $('scheduleForm').onsubmit = event => {
        event.preventDefault();
        const sorted = [...points].sort((a, b) => a.minute - b.minute);
        if (sorted.length > limit || sorted.some((p, i) => !Number.isInteger(p.minute) || p.minute < 0 || p.minute > 1439 ||
            sorted[i - 1]?.minute === p.minute || !Number.isFinite(p.temperature) || p.temperature < min || p.temperature > max)) {
          return setNotice('Укажите разные времена и уставки в допустимом диапазоне.');
        }
        void save(route, { enabled: $('scheduleOn').value === 'true', minutes: sorted.map(p => p.minute), setpoints: sorted.map(p => p.temperature) },
          { form: event.currentTarget });
      };
      editors();
    },
  };
}
