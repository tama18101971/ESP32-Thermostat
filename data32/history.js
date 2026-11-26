'use strict';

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
  return { html: heading + `<div class="split5">
    ${stat('Расчётный нагрев', fmt(history.estimatedHeatingSeconds / 60, 1) + ' мин')}
    ${stat('Расчётное охлаждение', fmt(history.estimatedCoolingSeconds / 60, 1) + ' мин')}</div>
    <section class="section5"><h2>Нагрев · ${history.heating.length}</h2>${cycles(history.heating, '#d8a17b')}</section>
    <section class="section5"><h2>Охлаждение · ${history.cooling.length}</h2>${cycles(history.cooling, '#bf733f')}</section>
    <section class="section5"><h2>Резервное регулирование</h2>
    ${row('Готовность', history.backupAvailable ? 'Доступно' : 'Недоступно')}
    ${row('Минимум циклов', history.minCyclesForBackup)}
    <div class="line5"><span>Текущий цикл</span><strong id="currentCycleLive">${escapeHTML(duration(currentCycle))}</strong></div>
    ${row('Прерванный цикл', history.interruptedCycleSeconds > 0 ? duration(history.interruptedCycleSeconds) : 'Нет')}
    ${row('Отклонённые циклы', history.rejected)}</section>
    <p class="note5">Длительности резервного алгоритма рассчитаны по сохранённым циклам.</p>` };
}
