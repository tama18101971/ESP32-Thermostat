#pragma once

namespace th::web {

inline constexpr char kRecoveryPage[] = R"RECOVERY(<!doctype html>
<html lang="ru"><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Обновление и восстановление термостата</title>
<style>
:root{color-scheme:light dark}body{max-width:48rem;margin:auto;padding:1.2rem;font:1rem/1.5 system-ui}
section{padding:1rem;margin:1rem 0;border:1px solid GrayText;border-radius:.65rem}h2{margin-top:0}
label{display:block;margin:.7rem 0}button,input,select{font:inherit;max-width:100%}button{padding:.35rem .7rem}
output{display:block;white-space:pre-wrap}iframe{width:100%;height:24rem;border:1px solid GrayText;margin-top:1rem}
[hidden]{display:none!important}.warning{font-weight:bold}
</style>
<h1>Обновление и восстановление</h1>
<p><a href="/">Термостат</a> · <a href="/api/ota/status">Диагностика OTA</a></p>
<output id="state" aria-live="polite">Запрашиваем состояние…</output>
<label>Токен устройства <input id="token" type="password" autocomplete="off" required></label>
<section id="update-firmware"><h2>Прошивка</h2>
<p>Во время записи реле выключится. После перезагрузки термостат продолжит управление и проверит новую сборку.</p>
<label>Образ <input id="firmware" type="file" accept=".bin"></label>
<label>Манифест образа <input id="firmwareManifest" type="file" accept=".json"></label>
<button id="flash">Записать прошивку…</button></section>
<section id="update-interface"><h2>Интерфейс</h2>
<p>Новый пакет займёт резервный каталог. Более старая резервная версия будет заменена. Текущая версия останется активной до подтверждения.</p>
<label>Пакет интерфейса <input id="ui" type="file" accept=".bin"></label>
<button id="install">Загрузить для проверки…</button>
<div id="trialControls" hidden><p>Откройте проверку и дождитесь загрузки предварительного просмотра. Подтвердите выпуск в течение двух минут.</p>
<button id="preview">Проверить выпуск</button> <button id="commit" disabled>Подтвердить выпуск</button>
<iframe id="frame" title="Проверка интерфейса" sandbox="allow-scripts" hidden></iframe></div>
<label>Проверенные выпуски <select id="releases"></select></label>
<button id="select">Открыть выбранный выпуск…</button></section>
<section id="emergency" hidden><h2>Аварийное восстановление</h2>
<p class="warning">Запись полного образа LittleFS уничтожит обе копии интерфейса. После обрыва снова откройте эту страницу и повторите запись.</p>
<label>Полный образ LittleFS <input id="filesystem" type="file" accept=".bin"></label>
<label>Манифест образа <input id="filesystemManifest" type="file" accept=".json"></label>
<button id="restore">Перезаписать LittleFS…</button></section>
<output id="result" role="status" aria-live="polite"></output>
<script>
'use strict';
const get = id => document.getElementById(id);
const buttons = ['flash', 'install', 'preview', 'commit', 'select', 'restore'];
let state, verified = '', busy = false;
const slotName = slot => ({'/ui_a':'A','/ui_b':'B','':'старый корень','/recovery':'восстановление'})[slot] || slot;
const phases = {starting:'Запуск', normal:'Рабочая загрузка', pending:'Идёт проверка прошивки',
  confirmed:'Прошивка подтверждена', diagnostic:'Ошибка самопроверки', rolled_back:'Выполнен откат',
  written:'Образ записан', receiving:'Идёт запись', ui_trial:'Интерфейс ожидает подтверждения',
  ui_committed:'Интерфейс подтверждён', ui_selected:'Интерфейс переключён', failed:'Запись прервана'};
function render() {
  const {active, candidate, available, filesystem, phase, stage, error, rollback} = state;
  get('state').textContent = `${state.profile} · ${state.firmware} · ${state.running.build || 'сборка неизвестна'}\n` +
    `${phases[rollback === 'rolled_back' && phase === 'normal' ? rollback : phase] || phase}` +
    `${phases[stage] ? ' · ' + phases[stage] : ''}${error ? ' · ' + error : ''}\n` +
    `LittleFS: ${filesystem.mounted ? filesystem.used + ' / ' + filesystem.total + ' Б' : 'недоступна'}` +
    ` · UI: ${active.id ? active.id + ' (' + slotName(active.directory) + ')' : 'восстановление'}`;
  const old = get('releases').value;
  get('releases').replaceChildren(...available.map(r => new Option(r.id + ' · ' + slotName(r.directory), r.id)));
  if (available.some(r => r.id === old)) get('releases').value = old;
  get('trialControls').hidden = !candidate.id;
  if (!candidate.id) {
    verified = '';
    if (!get('frame').hidden) get('frame').src = 'about:blank';
    get('frame').hidden = true;
  }
  get('emergency').hidden = Boolean(active.id);
  for (const id of buttons) get(id).disabled = busy || !state.canUpdate;
  get('install').disabled ||= !filesystem.mounted || Boolean(candidate.id);
  get('select').disabled ||= !available.length || Boolean(candidate.id);
  get('flash').disabled ||= Boolean(candidate.id);
  get('commit').disabled ||= !candidate.id || verified !== candidate.id;
}
async function refresh() {
  try {
    const response = await fetch('/api/ota/status', {cache:'no-store', signal:AbortSignal.timeout(3500)});
    if (!response.ok) throw Error(response.status);
    state = await response.json();
    render();
  } catch {
    get('state').textContent = 'Устройство временно недоступно. Статус будет запрошен снова.';
  }
}
function token() {
  const value = get('token').value.replace(/[\s-]/g, '');
  if (!/^[a-f0-9]{16}$/i.test(value)) throw Error('Введите 16 знаков токена устройства.');
  return value;
}
async function post(path, file, headers = {}) {
  headers['X-Auth-Token'] = token();
  if (file) headers['Content-Type'] = 'application/octet-stream';
  try {
    const response = await fetch(path, {method:'POST', headers, body:file, cache:'no-store'});
    const answer = await response.json();
    if (!response.ok) throw Error(answer.result || answer.error || response.status);
    return answer.result;
  } catch (error) {
    if (error instanceof TypeError) throw Error('Связь прервалась. Проверьте статус перед повторной записью.');
    throw error;
  }
}
function action(id, handler) {
  get(id).onclick = async () => {
    if (busy) return;
    busy = true;
    render();
    try { await handler(); }
    catch (error) { get('result').textContent = error.message; }
    finally { busy = false; await refresh(); }
  };
}
function file(id) {
  const chosen = get(id).files[0];
  if (!chosen) throw Error('Выберите файл.');
  return chosen;
}
async function image(id, route, message) {
  const payload = file(id);
  const manifestFile = file(id + 'Manifest');
  if (manifestFile.size > 4096) throw Error('Манифест слишком большой.');
  const manifest = JSON.parse(await manifestFile.text());
  if (manifest.format !== 1 || manifest.type !== id || manifest.profile !== state.profile ||
      manifest.layout !== state.layout || manifest.size !== payload.size || !/^[a-f0-9]{64}$/.test(manifest.sha256)) {
    throw Error('Манифест не соответствует файлу, плате или разметке.');
  }
  if (!confirm(message)) return;
  get('result').textContent = 'Идёт запись…';
  const headers = {'X-OTA-Profile':manifest.profile, 'X-OTA-Layout':manifest.layout,
    'X-OTA-Size':manifest.size, 'X-OTA-SHA256':manifest.sha256};
  if (id === 'firmware') {
    headers['X-OTA-API-Min'] = manifest.apiMin;
    headers['X-OTA-API-Max'] = manifest.apiMax;
  }
  await post(route, payload, headers);
  get('result').textContent = 'Образ записан. Ожидается перезагрузка.';
}
action('flash', () => image('firmware', '/api/ota/firmware' + (state.active.id ? '' : '?recovery=1'),
  'Начать запись прошивки и временно выключить реле?'));
action('restore', () => image('filesystem', '/api/ota/recovery-fs?erase=1',
  'Перезаписать LittleFS и уничтожить обе копии интерфейса?'));
action('install', async () => {
  const selected = file('ui');
  if (!confirm('Заменить содержимое резервного каталога и начать проверку?')) return;
  get('result').textContent = 'Загрузка интерфейса…';
  await post('/api/ota/ui', selected);
  get('result').textContent = 'Пакет записан. Проверьте выпуск перед подтверждением.';
});
get('preview').onclick = () => {
  verified = '';
  get('commit').disabled = true;
  get('frame').hidden = false;
  get('frame').src = '/index.html?trial=' + encodeURIComponent(state.candidate.id);
  get('result').textContent = 'Проверяем загрузку интерфейса и чтение состояния…';
};
window.addEventListener('message', async event => {
  if (event.origin !== 'null' || event.source !== get('frame').contentWindow ||
      !state?.candidate.id || event.data?.ui !== state.candidate.id) return;
  if (event.data.step === 'status') {
    let status;
    try {
      const response = await fetch('/api/status', {cache:'no-store', signal:AbortSignal.timeout(6000)});
      if (response.ok) status = await response.json();
    } finally {
      event.source.postMessage({ui:event.data.ui, step:'status', status}, '*');
    }
    return;
  }
  if (event.data.step !== 'checked') return;
  verified = event.data.ok ? event.data.ui : '';
  get('result').textContent = verified ? 'Проверка прошла. Можно подтвердить выпуск.' : 'Проверка интерфейса завершилась ошибкой.';
  render();
});
action('commit', async () => {
  await post('/api/ota/ui/commit?release=' + encodeURIComponent(verified), null, {'X-UI-Checked':verified});
  get('result').textContent = 'Интерфейс подтверждён. Откройте термостат заново.';
});
action('select', async () => {
  if (!confirm('Переключить интерфейс на ' + get('releases').value + '?')) return;
  await post('/api/ota/ui/select?release=' + encodeURIComponent(get('releases').value));
  get('result').textContent = 'Интерфейс переключён. Откройте термостат заново.';
});
refresh();
setInterval(() => { if (!busy) void refresh(); }, 4000);
</script></html>)RECOVERY";

} // namespace th::web
