'use strict';

function updateBackupCycle(s) {
  const box = $('backupLive');
  if (!box) return;
  const b = s.backup;
  const phase = backupPhase(b);
  const active = fresh() && s.mode === 'SENSOR BACKUP';
  const known = active && b.scheduleHeatingSeconds > 0 && b.scheduleCoolingSeconds > 0;
  const live = active ? row(b.coldStart ? 'Холодный старт' : 'Текущая фаза',
    [phase.name, b.suspended ? 'приостановлена' : 'осталось ' + phaseTime(phase.remaining)].filter(Boolean).join(' · ')) +
    (known ? row('Цикл при входе в резерв', phaseTime(b.scheduleHeatingSeconds) + ' + ' + phaseTime(b.scheduleCoolingSeconds) +
      ' = ' + phaseTime(b.scheduleHeatingSeconds + b.scheduleCoolingSeconds)) : '') : '';
  if (box.dataset.value !== live) {
    box.innerHTML = live;
    box.dataset.value = live;
  }
}

function historyView() {
  const route = '/api/history', history = required(route);
  const heading = title('05', 'История', 'Завершённые циклы и оценки резервного алгоритма.');
  if (!history || !Array.isArray(history.heating) || !Array.isArray(history.cooling)) return { html: heading + loadMessage(route) };
  const currentCycle = fresh() ? liveStatus().currentCycleSeconds : history.currentCycleSeconds;
  const max = Math.max(1, ...[...history.heating, ...history.cooling].map(cycle => Number(cycle.seconds) || 0));
  function cycles(entries, color) {
    if (!entries.length) return '<p class="empty5">Нет завершённых циклов.</p>';
    return entries.slice().reverse().map((cycle, i) => {
      const start = cycle.startEpoch > 0 ? cycle.startLocal : '';
      const end = cycle.endEpoch > 0 ? cycle.endLocal : '';
      const minutes = Math.round(cycle.seconds / 60);
      const elapsed = Number.isFinite(cycle.seconds)
        ? (minutes >= 60 ? Math.floor(minutes / 60) + ' ч ' : '') + minutes % 60 + ' мин'
        : '—';
      return `<div class="cycle5" title="${escapeHTML(start && end ? start + ' — ' + end : 'Время неизвестно')}">
        <span>${escapeHTML(start ? start.slice(11, 16) : '#' + (i + 1))}</span>
        <div class="bar5"><i style="width:${Number.isFinite(cycle.seconds) ? 100 * cycle.seconds / max : 0}%;background:${color}"></i></div>
        <strong>${elapsed}</strong></div>`;
    }).join('');
  }
  const heat = history.estimatedHeatingSeconds, cool = history.estimatedCoolingSeconds;
  const available = history.backupAvailable === true && Number.isSafeInteger(heat) && heat > 0 && Number.isSafeInteger(cool) && cool > 0;
  const daily = graphRelayUsage(required('/api/graph'));
  return { html: heading + `
    <div class="line5"><span>Текущая фаза</span><strong id="currentCycleLive">${phaseTime(currentCycle)}</strong></div>
    ${daily ? `<p class="muted5">${usagePeriod(daily)}</p><div class="split5 compactstats5">${graphRelayCards(daily)}</div>` : ''}
    <section class="section5 backup"><h2>Резервный цикл <small>SENSOR BACKUP</small></h2>
    ${available ? `<div class="split5 phases">
      ${stat('Нагрев', phaseTime(heat), 'hot') }
      ${stat('Охлаждение', phaseTime(cool), 'ice')}
      ${stat('Полный цикл', phaseTime(heat + cool))}</div>
      <div class="balance"><i style="width:${100 * heat / (heat + cool)}%"></i></div>
      <p class="note5">Расчёт по сохранённым циклам. При входе в резерв контроллер может ограничить длительность фаз.</p>` :
      '<p class="note5">Для расчёта недостаточно завершённых циклов.</p>'}
    <div id="backupLive"></div></section>
    <section class="section5"><h2>Нагрев · ${history.heating.length}</h2>${cycles(history.heating, '#d8a17b')}</section>
    <section class="section5"><h2>Охлаждение · ${history.cooling.length}</h2>${cycles(history.cooling, '#bf733f')}</section>
    <section class="section5"><h2>Резервное регулирование</h2>
    ${row('Готовность', history.backupAvailable ? 'Доступно' : 'Недоступно')}
    ${row('Минимум циклов', history.minCyclesForBackup)}
    ${row('Прерванный цикл', history.interruptedCycleSeconds > 0 ? duration(history.interruptedCycleSeconds) : 'Нет')}
    ${row('Отклонённые циклы', history.rejected)}</section>` };
}
